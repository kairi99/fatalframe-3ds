/* Task 6.82: see upool.h. Boundary-tag best-fit arena, 16-byte granularity, one spin lock (uploads run on the game and the render thread). */
#include "upool.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PORT_UPOOL_KIB
#define PORT_UPOOL_KIB 6144u
#endif
#define UP_MIN 8192u                    /* smaller buffers stay in malloc */
typedef struct { uint32_t size, prev, used, pad; } UpHdr;   /* size and prev include the header; prev 0 = first block. A block header takes p->gran bytes (16 or more) */
static UpPool mp;                       /* the upload arena; minfree: smallest 'largest free block' seen right after an allocation */
static uint32_t init_done;
#define LOCK(p) while (__sync_lock_test_and_set(&(p)->lk, 1)) {}
#define UNLOCK(p) __sync_lock_release(&(p)->lk)

static void up_pool_report(void)               /* host measurement: ZERO_UPPOOL_LOG=1 prints the arena at exit */
{
    unsigned v[5];
    up_pool_state(v);
    fprintf(stderr, "upool: arena %u KiB, peak live %u KiB, end live %u KiB, largest free %u KiB (worst after an allocation %u KiB), %u asks fell back to malloc\n", v[0], v[2], v[1], v[3], mp.minfree == 0xffffffffu ? v[0] : mp.minfree / 1024u, v[4]);
}

void up_pool_attach(UpPool *p, void *base, uint32_t size, uint32_t gran)   /* task 6.84: the same allocator over any aligned block (the 3DS mesh arena in linear memory) */
{
    UpHdr *h;
    memset(p, 0, sizeof *p);
    p->ap = (unsigned char *)base; p->asz = size & ~(gran - 1u); p->gran = gran; p->minfree = 0xffffffffu;
    h = (UpHdr *)p->ap; h->size = p->asz; h->prev = 0; h->used = 0;
}

void up_pool_init(void)
{
    const char *e = getenv("ZERO_UPPOOL_KIB");
    unsigned kib = e && *e ? (unsigned)atoi(e) : PORT_UPOOL_KIB;
    unsigned char *a;
    if (init_done) return;
    init_done = 1;
    if (getenv("ZERO_UPPOOL_LOG")) atexit(up_pool_report);
    if (!kib) return;                                   /* 0 = off: every buffer from malloc (the old behaviour) */
    a = (unsigned char *)malloc((size_t)kib * 1024u + 64u);
    if (!a) return;
    a = (unsigned char *)(((uintptr_t)a + 63u) & ~(uintptr_t)63u);   /* the unaligned original is never freed */
    up_pool_attach(&mp, a, kib * 1024u, 16u);
}

void *upp_alloc(UpPool *p, size_t n)                    /* 0 when it does not fit */
{
    UpHdr *best = 0, *h;
    uint32_t need;
    if (!p->ap || n > p->asz) return 0;
    need = (uint32_t)((n + p->gran - 1u) & ~(size_t)(p->gran - 1u)) + p->gran;
    LOCK(p);
    for (h = (UpHdr *)p->ap; (unsigned char *)h < p->ap + p->asz; h = (UpHdr *)((unsigned char *)h + h->size))
        if (!h->used && h->size >= need && (!best || h->size < best->size)) best = h;
    if (best) {
        if (best->size - need >= 2 * p->gran) {         /* split: the rest stays free */
            UpHdr *r = (UpHdr *)((unsigned char *)best + need), *nx;
            r->size = best->size - need; r->prev = need; r->used = 0;
            nx = (UpHdr *)((unsigned char *)r + r->size);
            if ((unsigned char *)nx < p->ap + p->asz) nx->prev = r->size;
            best->size = need;
        }
        best->used = 1;
        p->live += best->size; if (p->live > p->peak) p->peak = p->live;
        { uint32_t big = 0; for (h = (UpHdr *)p->ap; (unsigned char *)h < p->ap + p->asz; h = (UpHdr *)((unsigned char *)h + h->size)) if (!h->used && h->size > big) big = h->size; if (big < p->minfree) p->minfree = big; }
        UNLOCK(p);
        return (unsigned char *)best + p->gran;
    }
    p->nfall++;
    UNLOCK(p);
    return 0;
}

int upp_free(UpPool *p, void *q)                        /* 1 = the pointer was the pool's and is back, 0 = not ours */
{
    UpHdr *h, *nx;
    if (!p->ap || (unsigned char *)q <= p->ap || (unsigned char *)q >= p->ap + p->asz) return 0;
    LOCK(p);
    h = (UpHdr *)((unsigned char *)q - p->gran);
    p->live -= h->size; h->used = 0;
    nx = (UpHdr *)((unsigned char *)h + h->size);
    if ((unsigned char *)nx < p->ap + p->asz && !nx->used) h->size += nx->size;   /* merge with the next block */
    if (h->prev) {
        UpHdr *pv = (UpHdr *)((unsigned char *)h - h->prev);
        if (!pv->used) { pv->size += h->size; h = pv; }                      /* and with the previous one */
    }
    nx = (UpHdr *)((unsigned char *)h + h->size);
    if ((unsigned char *)nx < p->ap + p->asz) nx->prev = h->size;
    UNLOCK(p);
    return 1;
}

void upp_state(UpPool *p, unsigned *v)
{
    UpHdr *h;
    uint32_t big = 0;
    LOCK(p);
    for (h = (UpHdr *)p->ap; p->ap && (unsigned char *)h < p->ap + p->asz; h = (UpHdr *)((unsigned char *)h + h->size))
        if (!h->used && h->size > big) big = h->size;
    v[0] = p->asz / 1024u; v[1] = p->live / 1024u; v[2] = p->peak / 1024u; v[3] = big / 1024u; v[4] = p->nfall;
    UNLOCK(p);
}

void *up_big_alloc(size_t n)
{
    void *r;
    if (!init_done) up_pool_init();
    if (n >= UP_MIN && (r = upp_alloc(&mp, n))) return r;
    return malloc(n);
}

void up_big_free(void *p)
{
    if (!p) return;
    if (!upp_free(&mp, p)) free(p);
}

void up_pool_state(unsigned *v) { upp_state(&mp, v); }
