/* Texture cache (task 2.3), design decision 9: key = GS state (TexKey), validated by the generations of the GS memory pages the
 * texture was built from (pixels and CLUT), conversion on a miss or when a generation changed (texconv.c), byte budget with least
 * recently used eviction, deferred destruction of replaced textures. Render targets sampled as textures are resolved by the render core
 * before it comes here. The backend gets plain row-major RGBA (backend.h). Docs: docs/phase2/2.3-texture-cache.md.
 *
 * Hit path: hash, one key compare, one epoch compare (gsmem_epoch: no page of the model changed value since the entry was validated).
 * When the epoch moved, the entry's page generation sums are recomputed (a few pages); only if they differ is the texture rebuilt. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "texconv.h"
#include "../hal/gfx_gsmem.h"
#include "platform.h"
#include "rtime.h"
#include "wcopy.h"
#include "../hal/stall.h"      /* task 6.26 */
#define KEY_NE(a, b) (fastcmp_on() ? wdiffers((a), (b), sizeof *(b)) : memcmp((a), (b), sizeof *(b)) != 0)

#define MAXENT 1024
#define ST_POS 256                          /* upload positions (gsmem_stamp low word) an entry can be stamped at; a later position is verified the slow way */
#define ST_WORDS (ST_POS / 32)
#define NBUCKET 2048
#define MAXRET 512

typedef struct Ent {
    TexKey k;
    BkTexture h;
    uint32_t w, ht, fmt, bytes;
    uint64_t sum_pix, sum_clut;             /* page generation sums when the content was last verified */
    uint64_t raw_pix, raw_clut;             /* hashes of the words of those pages then: equal words = same texels even if the generations moved */
    uint64_t chash;                         /* FNV-1a of the pixels last handed to the backend */
    uint32_t st_regime, stbits[ST_WORDS];   /* gsmem_stamp() values at which the content was verified: bit `pos` of the regime `st_regime` (task 6.13) */
    uint32_t epoch, last_use, next;          /* next: index + 1 of the next entry in the bucket chain, 0 = end */
    float su, ou, sv, ov;
    uint8_t wrap_s, wrap_t, used, pad;
} Ent;

static Ent ents[MAXENT];
static uint16_t bucket[NBUCKET];             /* entry index + 1 */
static struct { BkTexture h; uint32_t frame, bytes; } ret0[MAXRET], *ret = ret0;   /* task 6.83c: grows (realloc) instead of destroying a texture younger than 2 frames */
static uint32_t ret_cap = MAXRET;
static TexKey neg[16];                       /* task 6.11: keys refused in frame neg_frame (the same sample is not converted again for every draw of a frame that cannot fit) */
static uint32_t nneg, neg_frame;
#define EV_N 4096
static uint64_t evicted[EV_N];               /* key hashes of recently evicted entries (counts re-conversions); a ring, so the count is a lower bound after 4096 evictions */
static uint32_t nev;
static uint32_t nret, cur_frame, total_bytes, ret_bytes, budget = 8u << 20, budget_init;   /* 8 MiB: docs/phase6/6.11-content-fixes.md (the console has about 22.4 MiB of linear memory after the backend start) */
static TexStats st;
static uint32_t warned_psm, warned_region;
static int dbg_reg;
static void dbg_stats(void)   /* ZERO_TEX_STATS=1 */
{
    fprintf(stderr, "texcache: lookups=%u hits=%u epoch_hits=%u stamp_hits=%u raw_hits=%u converts=%u same=%u updates=%u creates=%u entries=%u bytes=%u peak=%u evict=%u over_budget=%u target_hits=%u target_unsupported=%u budget=%u peak_all=%u reconverts=%u refused=%u convert_pixels=%llu reconvert_pixels=%llu\n",
            st.lookups, st.hits, st.epoch_hits, st.stamp_hits, st.raw_hits, st.converts, st.same_content, st.updates, st.creates, st.entries, total_bytes, st.bytes_peak,
            st.evictions, st.over_budget, st.target_hits, st.target_unsupported, budget, st.bytes_peak_all, st.reconverts, st.refused, (unsigned long long)st.convert_pixels, (unsigned long long)st.reconvert_pixels);
}

static uint32_t hkey(const TexKey *k)
{
    uint32_t h = k->tbp0 * 0x9E3779B1u;
    h ^= (k->tbw | k->psm << 8 | k->tw << 16 | k->th << 20) * 0x85EBCA6Bu;
    h ^= (k->cbp | k->csa << 14 | k->cpsm << 20) * 0xC2B2AE35u;
    h ^= (k->texa ^ k->flags << 27 ^ k->wm << 24 ^ k->region[0] ^ k->region[1] << 10 ^ k->region[2] << 20 ^ k->region[3]) * 0x27D4EB2Fu;
    return (h ^ (h >> 15)) & (NBUCKET - 1);
}

static Ent *find(const TexKey *k, uint32_t hb)
{
    uint32_t i = bucket[hb];
    while (i) {
        Ent *e = &ents[i - 1];
        if (!KEY_NE(&e->k, k))
            return e;
        i = e->next;
    }
    return 0;
}

static void budget_setup(void)
{
    if (!budget_init) {
        const char *e = getenv("ZERO_TEX_BUDGET_MB");
        budget_init = 1;
        if (e && *e)
            { int mb = atoi(e); budget = (uint32_t)(mb < 1 ? 1 : mb > 64 ? 64 : mb) << 20; }   /* task 6.83c: a 32 bit shift of a large value wrapped to 0 */
    }
}

void texcache_set_budget(uint32_t bytes)
{
    budget_init = 1;
    budget = bytes;
}

uint32_t texcache_budget(void)
{
    budget_setup();
    return budget;
}

void texcache_set_policy(uint32_t p)
{
    texconv_set_policy(p);
}

static void retire(BkTexture h, uint32_t bytes)
{
    if (!h)
        return;
    if (nret == ret_cap) {                   /* a young entry must not be destroyed (the GPU may read it): grow the table */
        void *n = (ret == ret0) ? malloc(ret_cap * 2 * sizeof ret[0]) : realloc(ret, ret_cap * 2 * sizeof ret[0]);
        if (!n) {                            /* out of memory: destroy the oldest now (the old behaviour) */
            bk_texture_destroy(ret[0].h);
            ret_bytes -= ret[0].bytes;
            memmove(&ret[0], &ret[1], (ret_cap - 1) * sizeof ret[0]);
            nret--;
        } else {
            if (ret == ret0) memcpy(n, ret0, sizeof ret0);
            ret = n; ret_cap *= 2;
        }
    }
    ret[nret].h = h;
    ret[nret].frame = cur_frame;
    ret[nret].bytes = bytes;
    ret_bytes += bytes;
    nret++;
}

static void texcache_frame_body(uint32_t frame);
void texcache_frame(uint32_t frame)
{
    int _s = st_in(ST_R_TEXCACHE, -1);
    texcache_frame_body(frame);
    st_out(_s);
}
static void texcache_frame_body(uint32_t frame)
{
    uint32_t i, j = 0;

    (void)frame;
    cur_frame++;
    for (i = 0; i < nret; i++) {
        if (ret[i].frame + 2 <= cur_frame) {
            bk_texture_destroy(ret[i].h);
            ret_bytes -= ret[i].bytes;
            st.retired_destroyed++;
        } else
            ret[j++] = ret[i];
    }
    nret = j;
}

/* task 6.97 rpfast=0|1 (ZERO_RPFAST, default 1; shared with the retained-picture row hash of render.c): the content hash of a converted texture is only compared with the hash of an earlier
 * conversion made by this same function, so any function of the bytes does. The word-at-a-time FNV needs a 64 bit multiply per word (about 4 cycles per byte on the ARM11, 1.1 MB per
 * 1,168 KB conversion); two 32 bit lanes, two words per step (one multiply on the dependent chain), read the same bytes. */
static int rpfast_on(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_RPFAST"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}
static uint64_t fnv64(const void *p, uint32_t n)
{
    const uint32_t *w = (const uint32_t *)p;
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t i, nw = n >> 2;
    if (rpfast_on()) {
        uint32_t h1 = 0x9e3779b9u, h2 = 0x7f4a7c15u, a, b;
#define CH_PAIR(a, c) { h1 = ((h1 >> 13 | h1 << 19) ^ (a)) * 0x85ebca6bu + (c) * 0xc2b2ae35u; h2 = (((h2 >> 19 | h2 << 13) ^ (a)) * 0x27d4eb2fu) ^ (c); }
        for (i = 0; i + 4 <= nw; i += 4) {
            uint32_t q[4];
            __builtin_prefetch(w + i + 24);
            memcpy(q, w + i, 16);
            CH_PAIR(q[0], q[1]) CH_PAIR(q[2], q[3])
        }
        for (; i < nw; i++) { memcpy(&a, w + i, 4); b = 0; CH_PAIR(a, b) }
        for (i = nw << 2; i < n; i++) { a = ((const uint8_t *)p)[i]; b = 1; CH_PAIR(a, b) }
#undef CH_PAIR
        h1 ^= n; h2 += n * 0x2545f491u;
        h1 ^= h1 >> 16; h1 *= 0x7feb352du; h1 ^= h1 >> 15; h1 *= 0x846ca68bu; h1 ^= h1 >> 16;
        h2 += h1; h2 ^= h2 >> 16; h2 *= 0x7feb352du; h2 ^= h2 >> 15; h2 *= 0x846ca68bu; h2 ^= h2 >> 16;
        return (uint64_t)h2 << 32 | h1;
    }
    for (i = 0; i < nw; i++)
        h = (h ^ w[i]) * 0x100000001b3ull;           /* word at a time: a change detector, not a published hash */
    for (i = nw << 2; i < n; i++)
        h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    return h;
}

static void unlink_ent(Ent *e)
{
    uint32_t hb = hkey(&e->k), i = bucket[hb], idx = (uint32_t)(e - ents) + 1, prev = 0;

    while (i) {
        if (i == idx) {
            if (prev)
                ents[prev - 1].next = e->next;
            else
                bucket[hb] = (uint16_t)e->next;
            return;
        }
        prev = i;
        i = ents[i - 1].next;
    }
}

static void drop(Ent *e)
{
    unlink_ent(e);
    if (e->h)
        retire(e->h, e->bytes);
    total_bytes -= e->bytes;
    st.entries--;
    if (e->fmt == BK_FMT_RGBA5551) st.fmt5551--; else st.fmt8888--;
    memset(e, 0, sizeof *e);
}

/* LRU entry not used in the current or the previous drawn frame, 0 if none */
static Ent *lru_victim(void)
{
    uint32_t i;
    Ent *best = 0;
    for (i = 0; i < MAXENT; i++) {
        Ent *e = &ents[i];
        if (e->used && e->last_use + 1 < cur_frame && (!best || e->last_use < best->last_use))
            best = e;
    }
    return best;
}

/* Evict least recently used entries (not used in the current or the previous drawn frame: backend.h) until `need_bytes` fit. 1 = fits, or exceeds the budget by at most 1/8
 * because everything else is in use by this or the previous frame (counted in over_budget, logged once); 0 = would exceed even that: the texture is refused (counted in
 * refused, logged once) and the draw is made untextured. Task 6.11. */
static int make_room(uint32_t need_bytes)
{
    while (total_bytes + need_bytes > budget) {
        Ent *v = lru_victim();
        if (!v)
            break;
        evicted[nev++ & (EV_N - 1)] = ((uint64_t)hkey(&v->k) << 32) | (v->k.tbp0 * 0x9E3779B1u ^ v->k.cbp * 0x85EBCA6Bu ^ (uint32_t)v->k.psm << 24 ^ (uint32_t)v->k.tw << 16 ^ (uint32_t)v->k.th << 8);
        drop(v);
        st.evictions++;
    }
    if (total_bytes + need_bytes <= budget)
        return 1;
    st.over_budget++;
    if (total_bytes + need_bytes > budget + (budget >> 3)) {
        st.refused++;
        if (!(warned_psm & 8u)) {
            warned_psm |= 8u;
            plat_log("texcache: OUT OF TEXTURE BUDGET: frame %u needs %u KiB more with %u KiB of the %u KiB budget held by textures of this and the previous frame; this texture is drawn untextured (counted in refused)\n",
                     (unsigned)cur_frame, (unsigned)(need_bytes / 1024), (unsigned)(total_bytes / 1024), (unsigned)(budget / 1024));
        }
        return 0;
    }
    if (!(warned_psm & 4u)) {
        warned_psm |= 4u;
        plat_log("texcache: texture budget exceeded by what this and the previous frame use (%u KiB held, budget %u KiB); allowed up to +1/8, counted in over_budget\n", (unsigned)(total_bytes / 1024), (unsigned)(budget / 1024));
    }
    return 1;
}

/* the pixel rectangle and the CLUT rectangle of a key, for the generation sums and the word hashes */
static void rects(const TexKey *k, uint32_t *w, uint32_t *h, uint32_t *has_clut, uint32_t *cbw, uint32_t *cx, uint32_t *cy, uint32_t *cw, uint32_t *ch)
{
    uint32_t psm = k->psm;

    *w = 1u << (k->tw > 10 ? 10 : k->tw); *h = 1u << (k->th > 10 ? 10 : k->th);
    *has_clut = psm == 19 || psm == 20 || psm == 27 || psm == 36 || psm == 44;
    if (k->flags & 2u) {
        *cbw = (k->texclut & 63) ? (k->texclut & 63) : 1; *cx = ((k->texclut >> 6) & 63) * 16; *cy = (k->texclut >> 12) & 1023;
        *cw = (psm == 19 || psm == 27) ? 256 : 16; *ch = 1;
    } else {
        *cbw = 1; *cx = 0; *cy = 0; *cw = 16; *ch = k->cpsm == 0 ? 16 : 32;
    }
}

/* the deferred uploads that overlap the key's pixel and CLUT pages reach the model; the others stay deferred (task 6.13). gsmem_sync_rect is all or nothing, so the order of the writes is kept. */
static void sync_key(const TexKey *k)
{
    uint32_t W, H, hc, cbw, cx, cy, cw, ch;

    rects(k, &W, &H, &hc, &cbw, &cx, &cy, &cw, &ch);
    gsmem_sync_rect(k->psm, k->tbp0, k->tbw, 0, 0, W, H);
    if (hc)
        gsmem_sync_rect(k->cpsm, k->cbp, cbw, cx, cy, cw, ch);
}

static void sums(const TexKey *k, uint64_t *pix, uint64_t *clut)
{
    uint32_t W, H, hc, cbw, cx, cy, cw, ch;

    rects(k, &W, &H, &hc, &cbw, &cx, &cy, &cw, &ch);
    *pix = gsmem_rect_gen_sum(k->psm, k->tbp0, k->tbw, 0, 0, W, H);
    *clut = hc ? gsmem_rect_gen_sum(k->cpsm, k->cbp, cbw, cx, cy, cw, ch) : 0;
}

static void hashes(const TexKey *k, uint64_t *pix, uint64_t *clut)
{
    uint32_t W, H, hc, cbw, cx, cy, cw, ch;

    rects(k, &W, &H, &hc, &cbw, &cx, &cy, &cw, &ch);
    *pix = gsmem_rect_hash(k->psm, k->tbp0, k->tbw, 0, 0, W, H);
    *clut = hc ? gsmem_rect_hash(k->cpsm, k->cbp, cbw, cx, cy, cw, ch) : 0;
}

static void fill_info(const Ent *e, TexInfo *o)
{
    o->tex = e->h;
    o->su = e->su; o->ou = e->ou; o->sv = e->sv; o->ov = e->ov;
    o->wrap_s = e->wrap_s; o->wrap_t = e->wrap_t;
    o->from_target = 0;
    o->pad = 0;
}

#define RECYCLE_AGE 4                      /* drawn frames without use after which the least recently used content of a key is replaced in place */
#define MAXVAR 4                           /* contents kept per key: the same GS state can name different pixels at different moments of a frame */

/* Task 6.13: a stamp is (regime, position in the upload sequence). One texture slot is looked up at 20 and more different positions of the same tick in the second room
 * (a draw after every few uploads), so the four stamps per entry that were kept before (oldest dropped) were evicted before they were needed again, in the cyclic
 * order of the tick: every lookup missed and the first miss wrote all deferred uploads into the model. A bitmap per entry holds every position of one regime; a new
 * regime clears it. */
static int has_stamp(const Ent *e, uint64_t stamp)
{
    uint32_t pos = (uint32_t)stamp;
    return stamp && pos < ST_POS && e->st_regime == (uint32_t)(stamp >> 32) && (e->stbits[pos >> 5] >> (pos & 31) & 1);
}

static void add_stamp(Ent *e, uint64_t stamp)
{
    uint32_t pos = (uint32_t)stamp;
    if (!stamp || pos >= ST_POS)
        return;
    if (e->st_regime != (uint32_t)(stamp >> 32)) {
        memset(e->stbits, 0, sizeof e->stbits);
        e->st_regime = (uint32_t)(stamp >> 32);
    }
    e->stbits[pos >> 5] |= 1u << (pos & 31);
}

static void count_fmt(const Ent *e, int d)
{
    if (e->fmt == BK_FMT_RGBA5551) st.fmt5551 += (uint32_t)d; else st.fmt8888 += (uint32_t)d;
}

/* hand converted pixels to the backend for entry `e`: in place if it was not drawn recently and has the same size and format, else a
 * new texture (the old one is retired). e->k must be set. */
static int put_pixels(Ent *e, const TexConv *c)
{
    uint32_t tag[6];
    BkTexture h;

    if (e->h && e->last_use + 1 < cur_frame && c->w == e->w && c->h == e->ht && c->fmt == e->fmt) {
        bk_texture_update(e->h, c->pixels);        /* nothing in flight can see the change */
        st.updates++;
        return 1;
    }
    e->last_use = cur_frame;                       /* the entry being built must not be its own eviction victim */
    if (!make_room(c->bytes))
        return 0;
    h = bk_texture_create(c->w, c->h, c->fmt, c->pixels);
    if (!h) {                                      /* the backend is out of memory: the draw is untextured, loudly once */
        st.refused++;
        if (!(warned_psm & 16u)) {
            warned_psm |= 16u;
            plat_log("texcache: the backend could not create a %ux%u texture (%u KiB held, budget %u KiB); drawn untextured (counted in refused)\n", (unsigned)c->w, (unsigned)c->h, (unsigned)(total_bytes / 1024), (unsigned)(budget / 1024));
        }
        return 0;
    }
    st.creates++;
    tag[0] = e->k.tbp0; tag[1] = e->k.tbw; tag[2] = e->k.psm; tag[3] = e->k.tw; tag[4] = e->k.th; tag[5] = e->k.cbp;
    bk_texture_tag(h, tag, 6);
    if (e->h) {
        retire(e->h, e->bytes);                    /* may still be referenced by draws of the current frame */
        total_bytes -= e->bytes;
        count_fmt(e, -1);
        st.entries--;
    }
    e->h = h;
    e->w = c->w; e->ht = c->h; e->fmt = c->fmt; e->bytes = c->bytes;
    total_bytes += c->bytes;
    st.entries++;
    count_fmt(e, 1);
    if (total_bytes > st.bytes_peak)
        st.bytes_peak = total_bytes;
    if (total_bytes + ret_bytes > st.bytes_peak_all)
        st.bytes_peak_all = total_bytes + ret_bytes;
    return 1;
}

static Ent *ent_alloc(const TexKey *k)
{
    uint32_t i, idx = MAXENT, hb;
    Ent *e;

    for (i = 0; i < MAXENT; i++)
        if (!ents[i].used) { idx = i; break; }
    if (idx == MAXENT) {
        Ent *v = lru_victim();
        if (!v)
            return 0;
        idx = (uint32_t)(v - ents);
        drop(v);
        st.evictions++;
    }
    e = &ents[idx];
    memset(e, 0, sizeof *e);
    e->k = *k;
    e->used = 1;
    e->last_use = cur_frame;
    hb = hkey(k);
    e->next = bucket[hb];
    bucket[hb] = (uint16_t)(idx + 1);
    return e;
}

static void fill_ent(Ent *e, const TexConv *c, uint64_t ch, uint64_t p, uint64_t cl, uint32_t ep, uint64_t stamp)
{
    hashes(&e->k, &e->raw_pix, &e->raw_clut);
    e->chash = ch;
    e->st_regime = 0;
    memset(e->stbits, 0, sizeof e->stbits);
    e->su = c->su; e->ou = c->ou; e->sv = c->sv; e->ov = c->ov; e->wrap_s = c->wrap_s; e->wrap_t = c->wrap_t;
    e->sum_pix = p; e->sum_clut = cl; e->epoch = ep;
    add_stamp(e, stamp);
    st.bytes = total_bytes;
}

static int unsupported_key(const TexKey *k, TexInfo *out)
{
    if (!(warned_psm & 1u)) {
        warned_psm |= 1u;
        plat_log("render: unsupported texture format (PSM 0x%x CPSM 0x%x tbp0 %u cbp %u csa %u flags %u), draw untextured\n", (unsigned)k->psm, (unsigned)k->cpsm, (unsigned)k->tbp0, (unsigned)k->cbp, (unsigned)k->csa, (unsigned)k->flags);
    }
    st.unsupported_psm++;
    out->tex = 0;
    return 0;
}

static int texcache_lookup_ex_body(const TexKey *k, TexInfo *out);
int texcache_lookup_ex(const TexKey *k, TexInfo *out)
{
    int _s = st_in(ST_R_TEXCACHE, -1), _r = texcache_lookup_ex_body(k, out);
    st_out(_s);
    return _r;
}
static int texcache_lookup_ex_body(const TexKey *k, TexInfo *out)
{
    uint32_t hb = hkey(k), ep, i, nvar = 0;
    uint64_t stamp = 0, p, cl, ch, rp = 0, rc = 0;
    int have_raw = 0;
    Ent *e, *hit = 0, *lru = 0;
    TexConv c;

    if (!dbg_reg) {                                       /* once: exit summary on stderr, byte budget */
        dbg_reg = 1;
        if (getenv("ZERO_TEX_STATS"))
            atexit(dbg_stats);
        budget_setup();
    }
    st.lookups++;
    if (!texconv_supported(k))                            /* task 6.10: decided by the key: no model read, no stamp, no materialisation of the deferred uploads */
        return unsupported_key(k, out);
    if (neg_frame == cur_frame && nneg) {                 /* refused earlier in this frame (over the hard cap): not converted again */
        for (i = 0; i < nneg; i++)
            if (!KEY_NE(&neg[i], k)) {
                out->tex = 0;
                return 0;
            }
    }
    ep = gsmem_epoch_now();
    if (!ep)
        stamp = gsmem_stamp();
    for (i = bucket[hb]; i;) {                           /* task 6.83c: an entry whose queued create failed on the backend thread is forgotten, the miss path creates it again */
        e = &ents[i - 1];
        i = e->next;
        if (!KEY_NE(&e->k, k) && e->h && bk_texture_failed(e->h))
            drop(e);
    }
    for (i = bucket[hb]; i; i = ents[i - 1].next) {      /* hit path: the variants of this key, the epoch or a stamp vouches for the content */
        e = &ents[i - 1];
        if (KEY_NE(&e->k, k))
            continue;
        if (!hit && (ep ? e->epoch == ep : has_stamp(e, stamp))) {
            hit = e;
            if (ep) st.epoch_hits++; else st.stamp_hits++;
        }
    }
    if (hit) {
        st.hits++;
        goto done;
    }
    sync_key(k);                                          /* from here on the model holds the logical state of the key's pages */
    ep = gsmem_epoch;
    stamp = gsmem_stamp();
    sums(k, &p, &cl);
    for (i = bucket[hb]; i; i = ents[i - 1].next) {
        e = &ents[i - 1];
        if (KEY_NE(&e->k, k))
            continue;
        nvar++;
        if (!lru || e->last_use < lru->last_use)
            lru = e;
        if (!hit && e->sum_pix == p && e->sum_clut == cl)
            hit = e;
    }
    if (!hit) {                                           /* generations moved: were the words rewritten with the same values (ping-pong uploads, a flush after a break)? */
        for (i = bucket[hb]; i; i = ents[i - 1].next) {
            e = &ents[i - 1];
            if (KEY_NE(&e->k, k))
                continue;
            if (!have_raw) {
                hashes(k, &rp, &rc);
                have_raw = 1;
            }
            if (e->raw_pix == rp && e->raw_clut == rc) {
                hit = e;
                e->sum_pix = p; e->sum_clut = cl;
                st.raw_hits++;
                break;
            }
        }
    }
    if (hit) {                                            /* pages unchanged since this content was converted */
        hit->epoch = ep;
        add_stamp(hit, stamp);
        st.hits++;
        goto done;
    }
    {
        int _s = st_in(ST_R_TEXCONV, -1), _ok;
        ST_INJECT(ST_INJ_TEXCONV);
        SP_V(SPR_TEXC, _ok = texconv_run(k, &c));
        st_out(_s);
        if (!_ok)
            return unsupported_key(k, out);
        ST_COUNT(ST_C_TEXCONV, 1); ST_COUNT(ST_C_TEXCONV_KB, (uint64_t)c.w * c.h * 4u / 1024u);
    }
    st.converts++;
    st.convert_pixels += (uint64_t)c.w * c.h;
    if (nev) {                                            /* was this key evicted before? */
        uint64_t m = ((uint64_t)hb << 32) | (k->tbp0 * 0x9E3779B1u ^ k->cbp * 0x85EBCA6Bu ^ (uint32_t)k->psm << 24 ^ (uint32_t)k->tw << 16 ^ (uint32_t)k->th << 8);
        uint32_t n = nev < EV_N ? nev : EV_N;
        for (i = 0; i < n; i++)
            if (evicted[i] == m) { st.reconverts++; st.reconvert_pixels += (uint64_t)c.w * c.h; evicted[i] = 0; break; }
    }
    if (c.region_fallback) {
        st.region_fallback++;
        if (!warned_region) {
            warned_region = 1;
            plat_log("render: texture region repeat window not a power of two aligned block, falling back to plain repeat (MINU/MAXU 0x%x 0x%x)\n",
                     (unsigned)k->region[0], (unsigned)k->region[1]);
        }
    }
    ch = fnv64(c.pixels, c.bytes);
    for (i = bucket[hb]; i; i = ents[i - 1].next) {       /* the model changed, the pixels may not have (the cache is keyed by GS state, not by page) */
        e = &ents[i - 1];
        if (!KEY_NE(&e->k, k) && e->chash == ch && e->w == c.w && e->ht == c.h && e->fmt == c.fmt) {
            hit = e;
            break;
        }
    }
    if (hit) {
        st.same_content++;
        hit->sum_pix = p; hit->sum_clut = cl; hit->epoch = ep;
        add_stamp(hit, stamp);
        goto done;
    }
    if (lru && (nvar >= MAXVAR || lru->last_use + RECYCLE_AGE < cur_frame))   /* too many contents for this key, or one that has not been used for a while: recycle it */
        e = lru;
    else {
        e = ent_alloc(k);
        if (!e) {
            out->tex = 0;
            return 0;
        }
    }
    if (!put_pixels(e, &c)) {
        if (!e->h) {                                      /* a new entry that never got a texture */
            unlink_ent(e);
            memset(e, 0, sizeof *e);
        }
        if (neg_frame != cur_frame) { neg_frame = cur_frame; nneg = 0; }
        if (nneg < 16) neg[nneg++] = *k;
        out->tex = 0;
        return 0;
    }
    fill_ent(e, &c, ch, p, cl, ep, stamp);
    hit = e;
done:
    hit->last_use = cur_frame;
    fill_info(hit, out);
    return 1;
}

BkTexture texcache_lookup(const TexKey *k)
{
    TexInfo t;
    texcache_lookup_ex(k, &t);
    return t.tex;
}

/* ------------------------------------------------------------ render target as texture (decision 10, task 2.3)
 * A texture whose pages are covered by one of the core's targets (the display buffers, the off-screen targets) is not converted from the
 * GS memory model (it holds no rendered pixels): the target's own texture is bound. Rule:
 *   - TBP0 equals the target's base (FBP*32), TBW equals the target's FBW (display: 10) and PSM is of the same storage class
 *     (CT32/CT24 with CT32/CT24, CT16/CT16S with CT16/CT16S): the texture is the top-left (1<<TW) x (1<<TH) texel window of the target.
 *     The texture coordinates the core emits (normalised to the GS texture size) are rescaled to the target's texture:
 *     u' = u * W / target_w, v' = v * H / target_h; for the display target (field 640x224 mapped to 320x240) u' = u * W / 640, v' = v * H / 224.
 *     A window larger than the target samples beyond its edge (REPEAT/CLAMP of the state then act on the target size, not the GS size).
 *   - Any other overlap of the texture's pages with a target (another base, another width or storage class, partial overlap):
 *     not supported; logged once; the texture is converted from the model (stale content).
 *   - No overlap: not a target texture. */
static void tg_extent(uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t h, uint32_t *b0, uint32_t *b1)
{
    uint32_t ph = (psm == 2 || psm == 10) ? 64 : 32, rows = (h + ph - 1) / ph;
    *b0 = fbp * 32;
    *b1 = *b0 + fbw * (rows ? rows : 1) * 32 - 1;
}

static int same_class(uint32_t a, uint32_t b)
{
    int a16 = (a == 2 || a == 10), b16 = (b == 2 || b == 10), a32 = (a == 0 || a == 1), b32 = (b == 0 || b == 1);
    return (a16 && b16) || (a32 && b32);
}

static int texcache_target_lookup_body(const TexKey *k, const uint32_t *disp_fbp, uint32_t ndisp, const TexTarget *tg, uint32_t ntg, TexInfo *ti);
int texcache_target_lookup(const TexKey *k, const uint32_t *disp_fbp, uint32_t ndisp, const TexTarget *tg, uint32_t ntg, TexInfo *ti)
{
    int _s = st_in(ST_R_TEXCACHE, -1), _r = texcache_target_lookup_body(k, disp_fbp, ndisp, tg, ntg, ti);
    st_out(_s);
    return _r;
}
static int texcache_target_lookup_body(const TexKey *k, const uint32_t *disp_fbp, uint32_t ndisp, const TexTarget *tg, uint32_t ntg, TexInfo *ti)
{
    uint32_t i, t0, t1, W = 1u << k->tw, H = 1u << k->th, e0, e1;
    float tw_, th_, sx, sy;
    BkTexture tex;
    int found = -1;                                    /* 0..: display base i, 100 + i: off-screen target i */

    if (!ndisp && !ntg)
        return 0;
    gsmem_rect_blocks(k->psm, k->tbp0, k->tbw, 0, 0, W, H, &t0, &t1);
    for (i = 0; i < ndisp && found < 0; i++) {
        tg_extent(disp_fbp[i], 10, 0, 224, &e0, &e1);
        if (t0 <= e1 && t1 >= e0) {
            if (k->tbp0 == disp_fbp[i] * 32 && k->tbw == 10 && same_class(k->psm, 0))
                found = (int)i;
            else
                goto unsup;
        }
    }
    /* Targets can share GS pages (room 1: the shadow maps 64x64, 256x256 and 128x128 are all at TBP 0x2800 with different TBW): an exact match (base, width,
     * class) is looked for first, so an overlapping target of another geometry earlier in the table does not turn the sample into a stale model read (task 3.4 D-A). */
    for (i = 0; i < ntg && found < 0; i++) {
        if (!tg[i].valid)
            continue;                                  /* an upload overwrote the target's pages since it was last drawn: the model holds the pixels */
        tg_extent(tg[i].fbp, tg[i].fbw, tg[i].psm, tg[i].h, &e0, &e1);
        if (t0 <= e1 && t1 >= e0 && k->tbp0 == tg[i].fbp * 32 && k->tbw == tg[i].fbw && same_class(k->psm, tg[i].psm))
            found = 100 + (int)i;
    }
    for (i = 0; i < ntg && found < 0; i++) {
        if (!tg[i].valid)
            continue;
        tg_extent(tg[i].fbp, tg[i].fbw, tg[i].psm, tg[i].h, &e0, &e1);
        if (t0 <= e1 && t1 >= e0)
            goto unsup;                                /* another base, width or class: not supported */
    }
    if (found < 0)
        return 0;
    if (found < 100) {
        tex = bk_target_texture(0);
        tw_ = 640.0f; th_ = 224.0f;
    } else {
        tex = bk_target_texture(tg[found - 100].id);
        tw_ = (float)tg[found - 100].w; th_ = (float)tg[found - 100].h;
    }
    if (!tex)
        goto unsup;
    sx = (float)W / tw_; sy = (float)H / th_;
    memset(ti, 0, sizeof *ti);
    ti->tex = tex; ti->su = sx; ti->sv = sy; ti->wrap_s = ti->wrap_t = 0xff; ti->from_target = 1;
    texcache_note_target(1);
    return 1;
unsup:
    texcache_note_target(0);
    if (!(warned_psm & 2u)) {
        warned_psm |= 2u;
        plat_log("render: unsupported texture partly covered by a render target (0x%x), converted from the stale GS memory model\n", (unsigned)k->tbp0);
    }
    return 0;
}

int texcache_image(const GfxXfer *x, const uint8_t *data, uint32_t nbytes)
{
    (void)x; (void)data; (void)nbytes;
    return 0;
}

void texcache_note_target(int hit)
{
    if (hit) st.target_hits++; else st.target_unsupported++;
}

const TexStats *texcache_stats(void)
{
    st.bytes = total_bytes;
    return &st;
}

/* Task 6.82: drop every entry and destroy every retired texture now (the console's video decoder needs ~9.4 MiB of linear memory the cache holds). Only between frames with the
 * render thread drained (movie_3ds.c): no draw refers to a handle. A dropped entry is converted again on its next use, as after an eviction. */
uint32_t texcache_purge(void)
{
    uint32_t i, n = 0;
    for (i = 0; i < MAXENT; i++)
        if (ents[i].used) { drop(&ents[i]); n++; }
    for (i = 0; i < nret; i++) { bk_texture_destroy(ret[i].h); ret_bytes -= ret[i].bytes; }
    nret = 0;
    return n;
}

void texcache_reset(void)
{
    uint32_t i;
    for (i = 0; i < MAXENT; i++)
        if (ents[i].used && ents[i].h)
            bk_texture_destroy(ents[i].h);
    for (i = 0; i < nret; i++)
        bk_texture_destroy(ret[i].h);
    nret = 0; ret_bytes = 0; nneg = 0; nev = 0;
    memset(ents, 0, sizeof ents);
    memset(bucket, 0, sizeof bucket);
    total_bytes = 0;
    cur_frame = 0;
    memset(&st, 0, sizeof st);
    warned_psm = warned_region = 0;
}
