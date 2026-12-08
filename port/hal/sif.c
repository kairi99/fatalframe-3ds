/* SIF: RPC client transport, SIF DMA, IOP heap/reboot/module loading, and an in-process
 * model of the two IOP RPC servers the game talks to. Task 1.3.
 *
 * Servers (ids from the EE-side callers, eeiop.c:78 and fileload.c:17):
 *
 *  0x19740512  IOPSYS.IRX main server (reference source: src/os/iop/iopmain.c IopDrvFunc)
 *     fn 0  init  : sceSdInit, ICdvdInit(0) (loads IMG_HD.BIN into EE RAM at IMG_BIN_ADDRESS
 *                   by SIF DMA), ISeInit, IAdpcmInit. Synchronous (mode 0).
 *     fn 1  cmds  : `size/32` IOP_COMMANDs, dispatched on cmd_no: 1-11 SE, 12-18 CDVD, 26-37
 *                   ADPCM (19-25 BGM are not dispatched by IopDrvFunc either). Returns &iop_stat.
 *     fn 2  status only. Returns &iop_stat.
 *     The reply is the 0x180-byte IOP_STAT copied to the caller's receive buffer.
 *     CDVD (real, from IMG_BD.BIN): cmd 14 IC_CDVD_LOAD_SECT {data1 file_no, data2 start
 *     sector (relative to IMG_BD.BIN), data3 size in BYTES (the field is named size_sector but
 *     iopcdvd.c reads it as bytes), data4 destination address, data5 target memory
 *     (0 EE, 1 IOP, 2 SPU), data6 request id 0..31}. The request is queued
 *     (fstat[id].stat = 1 WAIT) and serviced by the IOP timer thread: one step per vblank
 *     here; first step marks it LOADING (4), each following step moves up to 204800 bytes (the
 *     IOP's chunk size, iopcdvd.c ICdvdDataReadOnceSector) and the last one sets
 *     fstat[id].stat = 0 (FINISHED). The EE polls rcv_stat.cdvd.fstat[id] (eecdvd.c LoadEndFlgRenew /
 *     IsLoadEndIop). Replies are snapshots taken when the call executes, so a request is
 *     never reported finished in the reply of the call that queued it.
 *     cmd 12 INIT {data1: 0 once, 1 soft reset}; 13 LOAD / 15 SEEK complete immediately
 *     (unused by the game: LoadReqNFno returns -1); 16 SE_TRANS / 17 SE_TRANS_RESET drive
 *     iop_stat.cdvd.se_trans (0 idle, 1 busy, 2 finished: se_trans.c waits for 2); 18 BREAK drops
 *     the queue.
 *     Since task 5.1 nothing here is canned: the commands go to the game's own IOP module compiled natively
 *     (sound_iop.c, sound_libsd.c, spu2.c; docs/phase5/5.1-audio.md). Reply = the module's own iop_stat, copied when the
 *     call executes. Command 14 loads run in the module's iopcdvd.c (HAL_SELFTEST_LOAD still matches). The IOP
 *     model state of 1.3 (request queue, adpcm state machine) is gone; the description above of the queue timing
 *     now holds for the module's own state machine stepped at 240 Hz.
 *
 *  0x12358     older file-load server (fileload.c): fn 0 init, fn 1 request {u32 file_no,
 *     u32 ee_addr} -> loads IMG_BD file `file_no` into ee_addr synchronously; reply word 0 =
 *     1 on success, 0 on failure (the EE side never reads the reply: FileLoadNEnd returns 1).
 *     Nothing in the US build calls FileLoadInit, so the exact reply layout is a guess.
 *     Only the first 8 bytes of the 0x80-byte send buffer are used: FileLoadNReq sends 0x80
 *     bytes from a 64-byte static (game bug, never read here).
 *
 * Transport: sceSifBindRpc succeeds only after IOPSYS.IRX has been "loaded" and sets
 * client->serve to an opaque non-NULL handle. sceSifCallRpc mode 0 completes in the call;
 * mode 1 (NOWAIT) executes the server at once but delivers the reply (copy into the receive
 * buffer, end function) at the next sceSifCheckStatRpc on that client or the next vblank,
 * whichever is first; CheckStat returns 1 until then.
 * Not verified against the SDK binary; derived from the callers and the IOP reference source. */
#include <stdarg.h>
#include <string.h>

#include "typedefs.h"
#include "addresses.h"
#include "sce/sif.h"
#include "sce/sifrpc.h"
#include "sce/sifdev.h"
#include "sce/libsdr.h"
#include "os/eeiop/eeiop.h"
#include "hal.h"

#define IOP_RAM_SIZE 0x200000u
#define IOP_HEAP_BLOCKS 32
#define MAX_PEND 8
#define CDVD_CHUNK 204800u

/* ------------------------------------------------------------------ memory model */

#ifdef PORT_EE_HEAP
static unsigned char *g_iop_ram;    /* 2 MiB, allocated by hal_sif_init (task 2.1b heap variant) */
#else
static unsigned char g_iop_ram[IOP_RAM_SIZE] __attribute__((aligned(64)));
#endif

static int range_ok(const void *p, uint32_t len, const unsigned char *base, uint32_t size)
{
    uintptr_t a = (uintptr_t)p, b = (uintptr_t)base;
    return a >= b && a - b <= size && len <= size - (a - b);
}

int hal_iop_ptr_ok(const void *p, uint32_t len) { return range_ok(p, len, g_iop_ram, IOP_RAM_SIZE); }

int hal_ee_ptr_ok(const void *p, uint32_t len)
{
    return range_ok(p, len, port_ee_ram, PORT_EE_RAM_SIZE) ||
           range_ok(p, len, port_ee_far, PORT_EE_FAR_SIZE) ||
           range_ok(p, len, port_ee_spr, PORT_SPR_SIZE);
}

/* IOP heap: first-fit over a small block table (movie.c allocates ~160 KB + 2 more, frees them) */
static struct { uint32_t off, size; int live; } g_heap[IOP_HEAP_BLOCKS];

static void *iop_alloc(uint32_t size)
{
    uint32_t off = 0x1000, i; /* keep the first page unused so no allocation looks like NULL */
    size = (size + 63u) & ~63u;
    for (;;) {
        int clash = 0;
        for (i = 0; i < IOP_HEAP_BLOCKS; i++) {
            if (g_heap[i].live && off < g_heap[i].off + g_heap[i].size && g_heap[i].off < off + size) {
                off = g_heap[i].off + g_heap[i].size;
                clash = 1;
            }
        }
        if (!clash) break;
    }
    if (off + size > IOP_RAM_SIZE) return NULL;
    for (i = 0; i < IOP_HEAP_BLOCKS; i++) {
        if (!g_heap[i].live) {
            g_heap[i].live = 1; g_heap[i].off = off; g_heap[i].size = size;
            return g_iop_ram + off;
        }
    }
    return NULL;
}

static int iop_free(void *p)
{
    int i;
    for (i = 0; i < IOP_HEAP_BLOCKS; i++)
        if (g_heap[i].live && g_iop_ram + g_heap[i].off == p) { g_heap[i].live = 0; return 0; }
    return -1;
}

int sceSifInitIopHeap()
{
    HAL_CALL();
    hal_snd_lock_at(HAL_SL_INITHEAP);
    memset(g_heap, 0, sizeof g_heap);
    hal_snd_unlock();
    return 0;
}

void *sceSifAllocIopHeap(unsigned int size)
{
    void *r;
    HAL_CALL();
    hal_snd_lock_at(HAL_SL_ALLOC);
    r = iop_alloc(size);
    hal_snd_unlock();
    return r;
}

int sceSifFreeIopHeap(void *p)
{
    int r;
    HAL_CALL();
    hal_snd_lock_at(HAL_SL_FREE);
    r = iop_free(p);
    hal_snd_unlock();
    return r;
}

/* SIF DMA: host pointers are used on both sides (IOP "addresses" are pointers into g_iop_ram),
 * so a transfer is a memcpy once both ends are validated. Completes immediately. */
static unsigned int g_dma_id;

unsigned int sceSifSetDma(sceSifDmaData *sdd, int len)
{
    int i;
    HAL_CALL();
    for (i = 0; i < len; i++) if (sdd[i].size && hal_ee_ptr_ok((void *)(uintptr_t)sdd[i].addr, sdd[i].size)) { hal_snd_prep_drain(); break; }   /* task 6.78: the render thread is waited for outside the sound lock */
    hal_snd_lock_at(HAL_SL_SETDMA); /* task 6.75: IOP RAM and the module's buffers are shared with the audio thread */
    for (i = 0; i < len; i++) {
        void *src = (void *)(uintptr_t)sdd[i].data, *dst = (void *)(uintptr_t)sdd[i].addr;
        uint32_t n = sdd[i].size;
        int sok = hal_ee_ptr_ok(src, n) || hal_iop_ptr_ok(src, n);
        int dok = hal_ee_ptr_ok(dst, n) || hal_iop_ptr_ok(dst, n);
        if (!sok || !dok)
            plat_fatal("sceSifSetDma: bad transfer %p -> %p (%u bytes), not in EE RAM / IOP RAM", src, dst, (unsigned)n);
        if (n && hal_ee_ptr_ok(dst, n) && hal_snd_defer_dma(dst, src, n)) continue;   /* task 6.75: the audio thread's file-load copies are done by the game thread */
        { uint64_t c0 = plat_time_us();
        if (n && hal_ee_ptr_ok(dst, n)) { hal_snd_drain(); hal_snd_hold_part(HAL_SL_DRAIN, plat_time_us() - c0); }   /* task 6.14: the IOP's file loads land here; an upload or model packet may still be read in place from this buffer */
        memmove(dst, src, n);
        hal_snd_hold_part(HAL_SL_SETDMA_COPY, plat_time_us() - c0); }
    }
    hal_snd_unlock();
    return ++g_dma_id;
}

int sceSifDmaStat(unsigned int id)
{
    HAL_CALL();
    return -1; /* negative: transfer finished */
}

/* ------------------------------------------------------------------ IOP model */

/* The IOP sound module (iopmain/se/adpcm/cdvd, the game's own code) runs natively: sound_iop.c, sound_libsd.c, spu2.c.
 * This file only transports the RPC. Command 14 file loads now go through the module's cdvd code too. */
extern void hal_sound_init(void);
extern void hal_sound_reset(void);
extern void hal_sound_tick(void);
extern void hal_sound_report(void);
extern int hal_audio_log_on(void);
extern void *hal_sound_rpc(uint32_t fn, void *send, int ssize, void *out, int osize);

static int g_servers_up;     /* IOPSYS.IRX loaded */
static int g_modules;

/* sound command log */
static unsigned g_cmd_count[40];
static const char *const g_cmd_name[38] = {
    "NOTHING", "SE_INIT", "SE_PLAY", "SE_POS", "SE_STOP", "SE_VOL", "SE_EVOL", "SE_PITCH", "SE_ALLSTOP",
    "SE_MVOL", "SE_STE_MONO", "SE_QUIT", "CDVD_INIT", "CDVD_LOAD", "CDVD_LOAD_SECT", "CDVD_SEEK",
    "CDVD_SE_TRANS", "CDVD_SE_TRANS_RESET", "CDVD_BREAK", "BGM_INIT", "BGM_PLAY", "BGM_STOP", "BGM_PAUSE",
    "BGM_RESTART", "BGM_VOL", "BGM_QUIT", "ADPCM_INIT", "ADPCM_PLAY", "ADPCM_PRELOAD", "ADPCM_LOADEND_PLAY",
    "ADPCM_STOP", "ADPCM_PAUSE", "ADPCM_RESTART", "ADPCM_FADE_VOL", "ADPCM_POS", "ADPCM_MVOL",
    "ADPCM_SET_SPU2IRQ", "ADPCM_QUIT",
};

extern uint64_t hal_snd_rpc_mask;
const char *hal_sif_cmd_name(int n) { return n >= 0 && n < 38 ? g_cmd_name[n] : "?"; }

static void log_cmd(const IOP_COMMAND *c)
{
    int n = c->cmd_no;
    if (n < 0 || n > 37) { plat_log("sound-rpc: unknown command %d\n", n); return; }
    if (hal_audio_log_on() && n != 0)
        plat_log("audio-cmd: tick %u %s(%d) %d %d %d %d %d %d %d\n", hal_vblank_count(), g_cmd_name[n], n,
                 c->data1, c->data2, c->data3, c->data4, c->data5, c->data6, c->data7);
    if (g_cmd_count[n]++ == 0)
        plat_log("sound-rpc: first %s (%d): %d %d %d %d %d %d %d\n", g_cmd_name[n], n,
                 c->data1, c->data2, c->data3, c->data4, c->data5, c->data6, c->data7);
}

/* one IOP step is 1/240 s of audio; hal_vblank_tick runs 4 of them (800 frames) */
void hal_iop_tick(void)
{
    hal_sound_tick();
    hal_sif_deliver_all();
}

void *hal_iop_alloc(uint32_t size) { return iop_alloc(size); }
int hal_iop_free(void *p) { return iop_free(p); }

/* ------------------------------------------------------------------ RPC servers */

typedef struct { uint32_t id; } server_t;
static const server_t g_servers[] = { { 0x19740512u }, { 0x12358u } };
#define N_SERVERS (int)(sizeof g_servers / sizeof g_servers[0])

/* returns pointer to the reply block (copied to the caller's receive buffer) and its size */
static const void *server_call(uint32_t id, uint32_t fn, void *send, int ssize, int *rlen)
{
    static uint32_t fl_reply[16];
    *rlen = 0;
    if (id == 0x19740512u) {
        hal_snd_rpc_mask = 0;
        if (fn == 1 && send && ssize > 0) {
            int i, n = ssize / (int)sizeof(IOP_COMMAND);
            for (i = 0; i < n; i++)
                if (((const IOP_COMMAND *)send)[i].cmd_no > 0) { log_cmd(&((const IOP_COMMAND *)send)[i]); if (((const IOP_COMMAND *)send)[i].cmd_no < 40) hal_snd_rpc_mask |= 1ull << ((const IOP_COMMAND *)send)[i].cmd_no; }
        }
        *rlen = sizeof(IOP_STAT);
        {   /* task 6.75: the reply is copied inside the sound lock (the audio thread goes on stepping the module) */
            static unsigned char snap[sizeof(IOP_STAT)];
            return hal_sound_rpc(fn, send, ssize, snap, (int)sizeof snap);
        }
    }
    /* 0x12358 */
    memset(fl_reply, 0, sizeof fl_reply);
    if (fn == 1 && send && ssize >= 8) {
        uint32_t fno = ((const uint32_t *)send)[0], addr = ((const uint32_t *)send)[1];
        uint32_t start, size;
        if (!hal_img_entry(fno, &start, &size) && hal_ee_ptr_ok((void *)(uintptr_t)addr, size) &&
            hal_img_load(fno, (void *)(uintptr_t)addr) >= 0)
            fl_reply[0] = 1;
    }
    *rlen = sizeof fl_reply;
    return fl_reply;
}

/* ------------------------------------------------------------------ RPC client */

typedef struct {
    const void *key;       /* sceSifRpcData * of the client */
    void *recv;
    int rlen;
    unsigned char data[sizeof(IOP_STAT) > 64 ? sizeof(IOP_STAT) : 64];
    sceSifEndFunc func;
    void *para;
} pend_t;
static pend_t g_pend[MAX_PEND];

static void deliver(pend_t *p)
{
    if (p->recv && p->rlen > 0) memcpy(p->recv, p->data, p->rlen);
    if (p->func) p->func(p->para);
    p->key = NULL;
}

void hal_sif_deliver_all(void)
{
    int i;
    for (i = 0; i < MAX_PEND; i++)
        if (g_pend[i].key) deliver(&g_pend[i]);
}

void sceSifInitRpc(unsigned int mode)
{
    HAL_CALL();
}

int sceSifBindRpc(sceSifClientData *client, unsigned int rpc_number, unsigned int mode)
{
    int i;
    HAL_CALL();
    memset(client, 0, sizeof *client);
    for (i = 0; i < N_SERVERS; i++) {
        if (g_servers[i].id == rpc_number) {
            client->rpcd.pid = rpc_number;
            if (g_servers_up) client->serve = (struct _sif_serve_data *)&g_servers[i];
            return 0;
        }
    }
    plat_fatal("sceSifBindRpc: no server 0x%x exists in the IOP model (game would spin forever)", rpc_number);
}

int sceSifCallRpc(sceSifClientData *client, unsigned int rpc_number, unsigned int mode, void *send, int ssize,
                  void *receive, int rsize, sceSifEndFunc end_function, void *end_param)
{
    unsigned char sendcopy[1024];
    const void *reply;
    int rlen, i;
    HAL_CALL();
    if (!client->serve) return -1;
    if (ssize > (int)sizeof sendcopy) plat_fatal("sceSifCallRpc: send size %d too large for the model", ssize);
    /* the IOP works on its own copy; never read past what is needed (see 0x12358 note) */
    if (client->rpcd.pid == 0x12358u) ssize = ssize > 8 ? 8 : ssize;
    if (send && ssize > 0) memcpy(sendcopy, send, ssize);
    reply = server_call(client->rpcd.pid, rpc_number, sendcopy, ssize, &rlen);
    if (rlen > rsize) rlen = rsize;
    if (!receive) rlen = 0;
    if (!(mode & 1)) { /* synchronous */
        if (rlen > 0) memcpy(receive, reply, rlen);
        if (end_function) end_function(end_param);
        return 0;
    }
    for (i = 0; i < MAX_PEND; i++) {
        if (g_pend[i].key == &client->rpcd) plat_fatal("sceSifCallRpc: second call on a busy client (game must CheckStat first)");
    }
    for (i = 0; i < MAX_PEND; i++) {
        if (!g_pend[i].key) {
            g_pend[i].key = &client->rpcd;
            g_pend[i].recv = receive;
            g_pend[i].rlen = rlen;
            memcpy(g_pend[i].data, reply, rlen);
            g_pend[i].func = end_function;
            g_pend[i].para = end_param;
            return 0;
        }
    }
    plat_fatal("sceSifCallRpc: too many calls in flight");
}

int sceSifCheckStatRpc(sceSifRpcData *cd)
{
    int i;
    HAL_CALL();
    for (i = 0; i < MAX_PEND; i++) {
        if (g_pend[i].key == cd) {
            deliver(&g_pend[i]); /* the reply has arrived by the time the poll sees it */
            return 1;            /* this poll still reports busy; the next one reports idle */
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ IOP reboot / modules */

int sceSifRebootIop(const char *img)
{
    uint32_t lsn, size;
    HAL_CALL();
    if (!hal_cd_search(img, &lsn, &size)) plat_fatal("sceSifRebootIop: %s not on disc", img);
    g_servers_up = 0;
    g_modules = 0;
    hal_sound_reset();
    return 1;
}

int sceSifSyncIop()
{
    HAL_CALL();
    return 1;
}

int sceSifLoadModule(const char *filename, int args, const char *argp)
{
    uint32_t lsn, size;
    HAL_CALL();
    if (!hal_cd_search(filename, &lsn, &size)) plat_fatal("sceSifLoadModule: %s not on disc", filename);
    if (strstr(filename, "IOPSYS.IRX")) g_servers_up = 1;
    return ++g_modules;
}

/* ------------------------------------------------------------------ libsdr remote */

int sceSdRemoteInit()
{
    HAL_CALL();
    return 0;
}

/* sceSdRemote(async, command, args...): no SPU2 model yet. Each distinct command is logged once. */
int sceSdRemote(int arg, ...)
{
    static unsigned char seen[256];
    va_list ap;
    int cmd;
    HAL_CALL();
    va_start(ap, arg);
    cmd = va_arg(ap, int);
    va_end(ap);
    if (!seen[cmd & 255]) { seen[cmd & 255] = 1; plat_log("sound-rpc: sceSdRemote command 0x%x first seen (stub returns 0)\n", cmd); }
    return 0;
}

#ifdef PORT_EE_HEAP
extern void *port_big_alloc(unsigned long bytes, unsigned long align);
#endif
void hal_sif_init(void)
{
#ifdef PORT_EE_HEAP
    if (!g_iop_ram) g_iop_ram = port_big_alloc(IOP_RAM_SIZE, 64);
#endif
    hal_sound_init();
}

void hal_sif_report(void)
{
    int i, any = 0;
    for (i = 1; i <= 37; i++) {
        if (g_cmd_count[i]) {
            if (!any) plat_log("sound-rpc: commands seen (name = count):");
            any = 1;
            plat_log(" %s=%u", g_cmd_name[i], g_cmd_count[i]);
        }
    }
    if (any) plat_log("\n");
    hal_sound_report();
}
