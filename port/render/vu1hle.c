/* VU1 HLE (task 3.2). See vu1hle.h and docs/phase3/3.2-vu1-hle.md.
 *
 * Flow: the HAL delivers every persistent UNPACK (FLG clear: static header, lights, matrices, GIF templates) through vu1hle_unpack(): a
 * small image of VU qwords 0..127 is kept (`P`), with a generation counter that only moves when its contents change. The batch buffer
 * UNPACKs (FLG set) are collected by the HAL and handed over at MSCAL as zero copy descriptors; they are decoded here, never copied
 * into a memory image. Per MSCAL: identify program + entry, decode header and strips, write untransformed vertices of the family
 * format into the backend vertex buffer, strips become indexed triangle lists, and a draw is issued only when family, uniform
 * block, texture or blend/depth/alpha state changes.
 *
 * No heap allocation per batch or vertex; no function pointer calls per vertex. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <math.h>
#include "platform.h"
#include "render_int.h"
#include "vu1hle.h"
#include "wcopy.h"
#include "rtime.h"
#include "mprof.h"      /* task 6.22: render-side model-path profile (steps inside a batch) */
#ifdef PORT_RENDER_TIMING
#define MPR_IN() do { if (mp_rsamp) mp_rin(); } while (0)
#define MPR_OUT(st) do { if (mp_rsamp) mp_rout(st); } while (0)
#else
#define MPR_IN() ((void)0)
#define MPR_OUT(st) ((void)0)
#endif

#ifdef VU1_PROFILE                                  /* x86 only: cycle split of vu1hle_mscal, printed at exit */
#define PTS(k) do { uint64_t t_ = __builtin_ia32_rdtsc(); V.prof[k] += t_ - V.pt; V.pt = t_; } while (0)
#else
#define PTS(k) do { } while (0)
#endif
#ifdef VU1_IDENT
static unsigned long long id_rb;
#define IDRB(n) (id_rb += (n))
#else
#define IDRB(n) ((void)0)
#endif
#define MPR_N3(i, n) do { if (mp_on) mp_r[MPRV_N3 + (i)] += (uint64_t)(n); } while (0)      /* task 6.25: skin records (mprof.h MPRV_N3) */
#define MPR_N2(i, n) do { if (mp_on) mp_r[MPRV_N2 + (i)] += (uint64_t)(n); } while (0)      /* task 6.23: counters of the native=2 report (mprof.h MPRV_N2) */
static inline uint32_t ld32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
/* libc memcmp / memset are byte loops on the console (about 10 instructions per byte): word versions for the blocks and vertex buffers (all sizes are multiples of 4) */
static inline int words_eq(const void *a, const void *b, uint32_t n)
{
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    uint32_t i;
    for (i = 0; i < n / 4; i++)
        if (x[i] != y[i])
            return 0;
    return 1;
}
static inline void zero_words(void *p, uint32_t n)
{
    uint32_t *x = (uint32_t *)p, i;
    for (i = 0; i < n / 4; i++) {
        x[i] = 0;
        __asm__ volatile("");                       /* keeps gcc from turning the loop back into a libc memset call */
    }
}
#define PERSIST_QW 128u
#define MAXREG 768u
#define MAXSTRIP 96u
#define MAXSLOT 256u          /* strip slots per batch: the 464 qword buffer holds at most 231 */
#define BUF_QW 1024u

/* ---- entry table ---- */
typedef struct EntryInfo {
    const char *name;
    uint8_t family, textured, preset, no_lw, caster_pos_only, dead;
    int8_t sense;
} EntryInfo;
static const EntryInfo EI[VU1E_COUNT] = {
    /* name       family            tex pre no_lw posonly dead sense */
    { "unknown",  0,                0,  0,  0,  0,  0, 0 },
    { "DRAWTYPE2",    BK_FAM_LIT,      1, 0, 0, 0, 0, 1 },
    { "DRAWTYPE2W",   BK_FAM_LIT,      1, 0, 1, 0, 0, 1 },
    { "DRAWTYPE0",    BK_FAM_LIT,      0, 0, 1, 0, 0, -1 },
    { "MULTI",        0,               1, 0, 0, 0, 1, 1 },
    { "DIVP0",        BK_FAM_PRESET,   0, 1, 2, 0, 0, 1 },
    { "DP0",          BK_FAM_PRESET,   0, 1, 2, 0, 0, 1 },
    { "DIVP2",        BK_FAM_PRESET,   1, 1, 2, 0, 0, 1 },
    { "DP2",          BK_FAM_PRESET,   1, 1, 2, 0, 0, 1 },
    { "MULTIP",       0,               1, 1, 2, 0, 1, 1 },
    { "DIVPS",        BK_FAM_RECEIVER, 1, 1, 2, 0, 0, 1 },
    { "DPS",          BK_FAM_RECEIVER, 1, 1, 2, 0, 0, 1 },
    { "SHADOWDRAWTYPE2", BK_FAM_CASTER, 1, 0, 1, 0, 0, 1 },
    { "SHADOWDRAWTYPE0", BK_FAM_CASTER, 0, 0, 1, 1, 0, 1 },
};
const char *vu1hle_entry_name(uint32_t e) { return e < VU1E_COUNT ? EI[e].name : "?"; }

static uint32_t entry_of(uint32_t prog, uint32_t addr)
{
    switch (prog) {
    case VU1P_SG: return addr == 0x590 ? VU1E_DT2 : addr == 0xc78 ? VU1E_DT2W : addr == 0x12e0 ? VU1E_DT0 : addr == 0x1940 ? VU1E_MULTI : 0;
    case VU1P_P0: return addr == 0xf50 ? VU1E_DIVP0 : addr == 0x1ba0 ? VU1E_DP0 : 0;
    case VU1P_P2: return addr == 0xf50 ? VU1E_DIVP2 : addr == 0x2100 ? VU1E_DP2 : addr == 0x3178 ? VU1E_MULTIP : 0;
    case VU1P_S:  return addr == 0xb20 ? VU1E_DIVPS : addr == 0x1a60 ? VU1E_DPS : addr == 0x23b8 ? VU1E_SHADOW2 : addr == 0x2540 ? VU1E_SHADOW0 : 0;
    default: return 0;
    }
}

/* ---- state ---- */
typedef struct Region {
    int32_t lo, hi;               /* qword range [lo, hi) relative to TOPS that the descriptor writes (holes inside when cl > wl) */
    const GfxUnpack *u;
    uint8_t simple32;             /* 32 bit elements, S/V2/V3/V4 */
    uint8_t xyz_plain;            /* x, y, z come straight from the data at every write cycle position (V3/V4, unmasked components) */
    uint8_t xy_plain;
    uint8_t bpv;                  /* bytes per source vector */
} Region;

typedef struct UniCache {
    uint32_t gen, valid, cur;      /* task 6.4: two blocks; a rebuild goes into the one the open batch does not read, so the open batch never copies or compares its block */
    float view[6];
    uint8_t blk[2][sizeof(BkUniMain)];
} UniCache;

#define MAXBUCKET 16u
#define BUCKET_IDX 6144u            /* staged indices per texture bucket */
typedef struct Bucket {
    BkState st;                     /* full state of this bucket (texture and the texture dependent fields differ between buckets) */
    uint32_t n;
} Bucket;
/* task 6.4: a batch of the open unit when persistent meshes are on: converted data (kept alive until the unit is flushed) and where it goes */
#define MAXUB 2048u
typedef struct UBatch {
    uint8_t *data;                  /* vnum vertices of the family stride, then 16 bit indices relative to the batch's first vertex (BEnt.data) */
    uint32_t id, base_v;            /* id: identity of that conversion */
    uint32_t keep[3];               /* lipdep: strips that passed the facing test */
    uint16_t vnum, ni, ns, ni_all;  /* ni: indices that will be drawn (after the facing test), ni_all: in the data */
    uint8_t bucket, stable, lipdep;
} UBatch;
typedef struct Open3D {
    int open, reorder;              /* reorder: opaque depth tested draws, buckets by texture may be drawn in any order */
    int cached;                     /* unit built by the persistent mesh path: ub[] instead of staged indices */
    BkState rest;                   /* state with the texture binding fields cleared: the batch key */
    uint32_t uni_class, nuni;
    const uint8_t *ublk;            /* its uniform block: one of the two blocks of V.uc[uni_class] */
    BkState last_st;                /* the state of the batch that joined last and its bucket: the common repeat needs no search */
    uint32_t last_bucket, last_ok;
    uint32_t v_off, nv, nbuckets, nidx_total, nub;
    Bucket bk[MAXBUCKET];
    UBatch ub[MAXUB];
} Open3D;
static uint16_t bucket_idx[MAXBUCKET][BUCKET_IDX];

static struct {
    uint32_t up_n, prog;
    uint32_t P[PERSIST_QW][4];
    uint32_t gen;
    Region reg[MAXREG];
    uint32_t nreg, hint, serial;
    uint32_t sstamp[BUF_QW];       /* region starting at rel qword: stamp == serial */
    uint16_t sidx[BUF_QW];
    int32_t tops;
    UniCache uc[8];
    Open3D ob;
    uint32_t frame_v_off, frame_active;
    Vu1Stats st;
    void (*oracle)(const Vu1BatchInfo *);
    int force;
    FILE *stats_file;
    uint32_t f_strips, f_ent[VU1E_COUNT], dbg_uni[16];
    uint32_t floor_set[2048], f_floor, dbg;
    uint64_t prof[10], pt;
    uint32_t frame_no, f_mscal, f_draws, f_tris, f_verts, f_breaks[VU1_BREAKS], f_vbytes, f_ibytes;
    uint32_t seen_unk[32], nseen_unk;
    int init;
    uint32_t canon;                /* task 6.23: canonical uniform blocks (run setting canon, env ZERO_CANON): lanes no program reads are zero, unused light lanes are normalised */
    int sk_arm;                    /* task 6.25: the next MSCAL is the batch of a skin record: 1 convert / reuse the entry of (sk_key, sk_gen), 2 the same and also compare with the cached conversion (verify) */
    uint64_t sk_key;
    uint32_t sk_gen;
    int nat_arm;                   /* task 6.23: a native record is being parsed (miss): remember the entry its batch uses */
    uint64_t nat_last;             /* handle (slot | id << 12 | program << 40 | 1 << 63) of that entry, 0 = none */
    /* scratch for batches that are decoded but not drawn (oracle, forced) */
    uint8_t sv[MAXSLOT * 44];
    uint16_t si[MAXSLOT * 3];
} V;

uint32_t gfx_native_now __attribute__((weak));
const Vu1Stats *vu1hle_stats(void) { return &V.st; }
static void mesh_reset(void);
static void mesh_summary(void);
static uint32_t cc_n, cc_bad, cc_on = 2;       /* task 6.23 canon check counters */

void vu1hle_reset(void)
{
    FILE *f = V.stats_file;
    void (*o)(const Vu1BatchInfo *) = V.oracle;
    mesh_reset();
    int force = V.force;
    uint32_t canon = V.canon;
    memset(&V, 0, sizeof V);
    V.stats_file = f; V.oracle = o; V.force = force; V.init = 1; V.canon = canon;
}

void vu1hle_set_oracle(void (*fn)(const Vu1BatchInfo *), int force) { V.oracle = fn; V.force = force; }

static void once(uint32_t key, const char *what, uint32_t a, uint32_t b)
{
    uint32_t i;
    for (i = 0; i < V.nseen_unk; i++)
        if (V.seen_unk[i] == key)
            return;
    if (V.nseen_unk < 32)
        V.seen_unk[V.nseen_unk++] = key;
    plat_log("vu1hle: %s (0x%x, 0x%x)\n", what, (unsigned)a, (unsigned)b);
}

static void summary(void)
{
    uint32_t i;
    mesh_summary();
#ifdef VU1_PROFILE
    {
        static const char *nm[8] = { "regions", "header", "state (render_3d_state + inject)", "uniforms", "batch decision + bucket", "decode_body", "build_tris", "emit indices" };
        uint64_t tot = 0;
        for (i = 0; i < 8; i++) tot += V.prof[i];
        for (i = 0; i < 8; i++)
            plat_log("vu1hle: profile %-34s %5.1f%% (%llu cycles per drawn batch)\n", nm[i], 100.0 * (double)V.prof[i] / (double)(tot ? tot : 1), (unsigned long long)(V.prof[i] / (V.st.drawn[1] + V.st.drawn[2] + V.st.drawn[3] + V.st.drawn[6] + V.st.drawn[7] + V.st.drawn[8] + V.st.drawn[10] + V.st.drawn[11] + V.st.drawn[12] + V.st.drawn[13] + 1)));
    }
#endif
    plat_log("vu1hle: summary unknown=%u bad_batch=%u dead=%u overflow=%u unp_lost=%u unp_unsupported=%u draws=%u verts=%u tris=%u strips=%u\n",
             (unsigned)V.st.unknown, (unsigned)V.st.bad_batch, (unsigned)V.st.dead_entry, (unsigned)V.st.overflow, (unsigned)V.st.unp_lost,
             (unsigned)V.st.unp_unsupported, (unsigned)V.st.draws, (unsigned)V.st.verts, (unsigned)V.st.tris, (unsigned)V.st.strips);
    if (cc_n)
        plat_log("vu1hle: canon check: %u blocks compared through the reference shader (128 vertices each), %u differed\n", (unsigned)cc_n, (unsigned)cc_bad);
    if (V.st.nat_batches)
        plat_log("vu1hle: native records drew %u batches and %u vertices (of %u batches and %u vertices drawn in all)\n", (unsigned)V.st.nat_batches, (unsigned)V.st.nat_verts,
                 (unsigned)(V.st.drawn[1] + V.st.drawn[2] + V.st.drawn[3] + V.st.drawn[6] + V.st.drawn[7] + V.st.drawn[8] + V.st.drawn[10] + V.st.drawn[11] + V.st.drawn[12] + V.st.drawn[13]), (unsigned)V.st.verts);
    if (getenv("ZERO_VU1_DEBUG"))
        plat_log("vu1hle: uniform break diffs per qword group (hdr, WS 8-11, CM 12-15, ROT 16-19, LW 20-23, fog, light dirs 25-30, spot/point geom 31-45, colours 46-66, view; class change): %u %u %u %u %u %u %u %u %u %u %u class=%u\n",
                 (unsigned)V.dbg_uni[0], (unsigned)V.dbg_uni[1], (unsigned)V.dbg_uni[2], (unsigned)V.dbg_uni[3], (unsigned)V.dbg_uni[4], (unsigned)V.dbg_uni[5], (unsigned)V.dbg_uni[6],
                 (unsigned)V.dbg_uni[7], (unsigned)V.dbg_uni[8], (unsigned)V.dbg_uni[9], (unsigned)V.dbg_uni[10], (unsigned)V.dbg_uni[15]);
    for (i = 1; i < VU1E_COUNT; i++)
        if (V.st.mscal[i])
            plat_log("vu1hle: entry %-16s mscal=%u decoded=%u\n", EI[i].name, (unsigned)V.st.mscal[i], (unsigned)V.st.drawn[i]);
}

static void init_once(void)
{
    const char *e;
    V.init = 1;
    V.dbg = getenv("ZERO_VU1_FLOOR") != 0;
    e = getenv("ZERO_CANON");
    V.canon = (e && atoi(e) != 0) || (getenv("ZERO_NATIVE") && atoi(getenv("ZERO_NATIVE")) >= 2);       /* native=2 builds canonical blocks only (its header and material records carry no stale words) */
    atexit(summary);
    e = getenv("ZERO_VU1_STATS");
    if (e && *e)
        V.stats_file = fopen(e, "w");
}

/* ---------------------------------------------------------------- UNPACK element access (generic, slow path) */
static void src_vec(const GfxUnpack *u, uint32_t si, uint32_t out[4])
{
    uint32_t vn = u->vn, vl = u->vl, k;
    const uint8_t *p;
    out[0] = out[1] = out[2] = out[3] = 0;
    if (si >= u->nsrc)
        return;
    if (vl == 3) {                                         /* V4-5 */
        uint32_t px;
        p = u->data + si * 2;
        px = p[0] | (uint32_t)p[1] << 8;
        out[0] = (px & 31u) << 3; out[1] = ((px >> 5) & 31u) << 3; out[2] = ((px >> 10) & 31u) << 3; out[3] = (px >> 15) << 7;
        return;
    } else {
        uint32_t w = 4u >> vl, ne = vn ? vn + 1 : 1, gs = w * ne, e[4] = { 0, 0, 0, 0 };
        p = u->data + (size_t)si * gs;
        for (k = 0; k < ne; k++) {
            const uint8_t *q = p + k * w;
            uint32_t v;
            if (w == 4) v = q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24;
            else if (w == 2) { v = q[0] | (uint32_t)q[1] << 8; if (!u->usn) v = (uint32_t)(int32_t)(int16_t)v; }
            else { v = q[0]; if (!u->usn) v = (uint32_t)(int32_t)(int8_t)v; }
            e[k] = v;
        }
        if (vn == 0) out[0] = out[1] = out[2] = out[3] = e[0];
        else if (vn == 1) { out[0] = e[0]; out[1] = e[1]; out[2] = e[0]; out[3] = e[1]; }
        else if (vn == 2) { out[0] = e[0]; out[1] = e[1]; out[2] = e[2]; out[3] = 0; }
        else { out[0] = e[0]; out[1] = e[1]; out[2] = e[2]; out[3] = e[3]; }
    }
}

/* the four words one write cycle position `c` of source vector `si` produces; written[k] = 0 for write protected components */
static void masked_vec(const GfxUnpack *u, uint32_t si, uint32_t c, uint32_t out[4], uint32_t written[4])
{
    uint32_t v[4], k;
    src_vec(u, si, v);
    for (k = 0; k < 4; k++) {
        uint32_t m = u->masked ? (u->mask >> ((c < 3 ? c : 3) * 8 + k * 2)) & 3u : 0;
        written[k] = 1;
        if (m == 0) out[k] = v[k];
        else if (m == 1) out[k] = u->row[k];
        else if (m == 2) out[k] = u->col[c < 3 ? c : 3];
        else { out[k] = 0; written[k] = 0; }
    }
}

/* ---------------------------------------------------------------- persistent block (FLG clear UNPACKs) */
void vu1hle_unpack(const GfxUnpack *u)
{
    uint32_t i, a, c = 0, si = 0, k, changed = 0;
    int fill = u->cl < u->wl;

    if (u->mode != 0 || u->vl != 0) {
        V.st.unp_unsupported++;
        once(0x1000u + u->mode * 16 + u->vl, "persistent UNPACK with STMOD / non-32-bit format, written unmodified", u->mode, u->vl);
    }
    if (u->addr >= PERSIST_QW) {
        once(0x2000u + (u->addr >> 4), "persistent UNPACK above qword 127 ignored", u->addr, u->num);
        return;
    }
    /* fast path: V4-32, no mask, contiguous */
    if (u->vn == 3 && u->vl == 0 && !u->masked && !fill && (u->cl == u->wl || u->cl == 0) && u->addr + u->nsrc <= PERSIST_QW) {
        uint32_t nw = u->nsrc * 4u, w, diff = 0;
        uint32_t *dst = V.P[u->addr];
        if (!render_drawing()) {                       /* task 6.4: a tick that is not drawn: copy without comparing (the game resends the 46 qword model header for every batch,
                                                        * 240 KB a tick); the generation moves, the uniform blocks are rebuilt once when drawing resumes */
            wcopy(dst, u->data, nw * 4u);
            V.gen++;
            return;
        }
        {
            const uint32_t *src = (const uint32_t *)u->data;        /* payload words are 4 byte aligned; nw is a multiple of 4 */
            w = 0;
#if defined(__arm__) && !defined(__thumb__)
            if (fastcmp_on()) {                                      /* task 6.16: one LDM per side and a conditional STM per qword (11 instructions, the loop below takes about 20) */
                uint32_t *dp = dst, left = nw / 4u, d;
                const uint32_t *sp = src;
                while (left--) {
                    __asm__ volatile("ldmia %1!, {r2-r5}\n\tldmia %2, {r6-r9}\n\teor r6, r6, r2\n\teor r7, r7, r3\n\teor r8, r8, r4\n\teor r9, r9, r5\n\torr r6, r6, r7\n\torr r8, r8, r9\n\torrs %0, r6, r8\n\tstmne %2, {r2-r5}\n\tadd %2, %2, #16"
                                     : "=&r"(d), "+r"(sp), "+r"(dp) : : "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "cc", "memory");
                    diff |= d;
                }
                w = nw;
            }
#endif
            for (; w < nw; w += 4) {
                uint32_t x0 = src[w], x1 = src[w + 1], x2 = src[w + 2], x3 = src[w + 3];
                if ((dst[w] ^ x0) | (dst[w + 1] ^ x1) | (dst[w + 2] ^ x2) | (dst[w + 3] ^ x3)) {
                    dst[w] = x0; dst[w + 1] = x1; dst[w + 2] = x2; dst[w + 3] = x3;
                    diff = 1;
                }
            }
        }
        if (diff) { V.gen++; V.st.persist_gen++; }
        return;
    }
    a = u->addr;
    for (i = 0; i < u->num; i++) {
        uint32_t out[4], wr[4];
        masked_vec(u, si, c, out, wr);
        if (a < PERSIST_QW)
            for (k = 0; k < 4; k++)
                if (wr[k] && V.P[a][k] != out[k]) { V.P[a][k] = out[k]; changed = 1; }
        a++; c++;
        if (fill) {
            if (c <= u->cl) si++;
            else if (c == u->wl) c = 0;
        } else {
            si++;
            if (c >= u->wl) { a += u->cl - u->wl; c = 0; }
        }
    }
    if (changed) { V.gen++; V.st.persist_gen++; }
}

void vu1hle_mpg(uint32_t addr, uint32_t ninstr)
{
    if (addr == 0)
        V.up_n = 0;
    V.up_n += ninstr;
}

/* ---------------------------------------------------------------- batch regions */
static void build_regions(const GfxMscal *m)
{
    uint32_t i;
    V.nreg = 0; V.hint = 0; V.tops = (int32_t)m->tops; V.serial++;
    for (i = 0; i < m->nunp; i++) {
        const GfxUnpack *u = &m->unp[i];
        Region *r;
        uint32_t n = u->num, span;
        int32_t rel = (int32_t)u->addr - (int32_t)m->tops;
        if (!u->nbytes || rel < 0 || rel >= (int32_t)BUF_QW)
            continue;
        if (V.nreg >= MAXREG)
            break;
        if (u->mode != 0 || u->cl < u->wl) {
            V.st.unp_unsupported++;
            once(0x3000u + u->mode * 16 + (u->cl < u->wl), "UNPACK with STMOD or fill write (CL < WL) in a batch buffer", u->cl, u->wl);
            continue;
        }
        V.sstamp[rel] = V.serial; V.sidx[rel] = (uint16_t)V.nreg;
        r = &V.reg[V.nreg++];
        span = u->cl == u->wl || u->cl == 0 ? n : ((n - 1) / u->wl) * u->cl + ((n - 1) % u->wl) + 1;
        r->lo = rel; r->hi = rel + (int32_t)span; r->u = u;
        r->simple32 = (u->vl == 0);
        r->bpv = (uint8_t)(4u * (u->vn ? u->vn + 1u : 1u));
        r->xyz_plain = r->simple32 && u->vn >= 2 && (!u->masked || ((u->mask & 0x3f3f3f3fu) == 0));
        r->xy_plain = r->simple32 && u->vn >= 1 && (!u->masked || ((u->mask & 0x0f0f0f0fu) == 0));
    }
}

static const Region *find_reg(int32_t rel)
{
    uint32_t i;
    if ((uint32_t)rel < BUF_QW && V.sstamp[rel] == V.serial)       /* the common case: the lookup starts where an UNPACK starts */
        return &V.reg[V.sidx[rel]];
    for (i = V.nreg; i-- > 0;) {                                    /* latest UNPACK that covers the address wins */
        const Region *r = &V.reg[i];
        if (rel >= r->lo && rel < r->hi) {
            const GfxUnpack *u = r->u;
            if (u->cl != u->wl && u->cl && (uint32_t)(rel - r->lo) % u->cl >= u->wl)
                continue;                                         /* a hole between write cycles */
            return r;
        }
    }
    return 0;
}

/* one vector, general path (header, tags, A+D). Returns 0 if the address was not written by the batch. */
static int get4(int32_t rel, uint32_t out[4])
{
    const Region *r = find_reg(rel);
    const GfxUnpack *u;
    uint32_t off, si, c, wr[4];
    IDRB(16);
    if (!r) { out[0] = out[1] = out[2] = out[3] = 0; return 0; }
    u = r->u;
    off = (uint32_t)(rel - r->lo);
    if (u->cl == u->wl || u->cl == 0) { si = off; c = u->wl ? off % u->wl : off; }
    else { si = (off / u->cl) * u->wl + off % u->cl; c = off % u->cl; }
    masked_vec(u, si, c, out, wr);
    return 1;
}

/* n vectors at qword rel0, rel0 + qstep, ... ; ncomp (2 or 3) floats each into dst (stride in floats). Returns 0 if any vector is missing. */
static int gather(int32_t rel0, uint32_t qstep, uint32_t n, uint32_t ncomp, float *dst, uint32_t dstride)
{
    const Region *r = find_reg(rel0);
    uint32_t i;
    if (!n)
        return 1;
    if (r && (ncomp == 3 ? r->xyz_plain : r->xy_plain)) {
        const GfxUnpack *u = r->u;
        int32_t last = rel0 + (int32_t)((n - 1) * qstep);
        uint32_t si0 = 0, sstep = 0;
        int ok = last < r->hi;
        if (ok) {
            if (u->cl == u->wl || u->cl == 0) { si0 = (uint32_t)(rel0 - r->lo); sstep = qstep; }
            else if (qstep == u->cl && u->wl == 1 && (uint32_t)(rel0 - r->lo) % u->cl == 0) { si0 = (uint32_t)(rel0 - r->lo) / u->cl; sstep = 1; }
            else ok = 0;
        }
        if (ok && si0 + (n - 1) * sstep < u->nsrc) {
            const uint8_t *p = u->data + (size_t)si0 * r->bpv;
            uint32_t pstep = sstep * r->bpv;
            IDRB(n * ncomp * 4);
            if (ncomp == 3)
                for (i = 0; i < n; i++) { memcpy(dst, p, 12); p += pstep; dst += dstride; }
            else
                for (i = 0; i < n; i++) { memcpy(dst, p, 8); p += pstep; dst += dstride; }
            return 1;
        }
    }
    IDRB(n * 16);
    for (i = 0; i < n; i++) {                                 /* general path */
        uint32_t w[4];
        if (!get4(rel0 + (int32_t)(i * qstep), w))
            return 0;
        memcpy(dst, w, ncomp * 4);
        dst += dstride;
    }
    return 1;
}

/* ---------------------------------------------------------------- uniform blocks */
static float fl(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static float ifl(uint32_t w) { return (float)(int32_t)w; }

/* Task 6.23: canonical form of a main (LIT / PRESET) uniform block, applied when canon is on. A block is a function of what the programs read, not of what the packets that carried it
 * happened to hold in lanes nobody reads: (1) qwords and lanes that neither the shaders (bk_c3d_main.v.pica), the reference (vu1sw.c) nor the backend packing (bk_c3d_uni.c) read are zero:
 * q0, q1 y z w (q1 x is the cull sign), q19, q39-41, q45, the w lane of the vectors read as xyz (q16-18, q20-23, q25-38, q42-44, q48-66; q47.w is the alpha, q24 and q46 are read whole);
 * (2) a light that has no colour is not a light: spot light i (colours q54+i, q57+i) with both colours zero gets the position of the first light that has one (so it cannot change which
 * of the "any N.d >= 0.001" / "any c >= 0" gates of the program a lane could set), axis 0, I = 1 (c < 0), J = 0, B = 0; point light i (colours q61+i, q64+i, b q60.i) with colours and b zero gets
 * position 0. The game leaves such lanes with whatever the packet buffer held; the VU programs' own gates make the result depend on them only for lights without colour. */
static inline int nz3(const float *v) { return v[0] != 0.0f || v[1] != 0.0f || v[2] != 0.0f; }
static void canon_main(float (*b)[4])
{
    uint32_t q, i;
    for (i = 0; i < 4; i++) b[0][i] = b[19][i] = b[45][i] = 0.0f;
    b[1][1] = b[1][2] = b[1][3] = 0.0f;
    for (q = 39; q <= 41; q++) b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
    for (q = 16; q <= 18; q++) b[q][3] = 0.0f;
    for (q = 20; q <= 23; q++) b[q][3] = 0.0f;
    for (q = 25; q <= 38; q++) b[q][3] = 0.0f;
    for (q = 42; q <= 44; q++) b[q][3] = 0.0f;
    for (q = 48; q <= 66; q++) b[q][3] = 0.0f;
    if (b[VQ_EXTRA][1] > 0.0f) {
        int first = -1;
        for (i = 0; i < 3; i++)
            if (nz3(b[VQ_SDIF + i]) || nz3(b[VQ_SSPC + i])) { first = (int)i; break; }
        for (i = 0; i < 3; i++) {
            if (nz3(b[VQ_SDIF + i]) || nz3(b[VQ_SSPC + i]))
                continue;
            b[VQ_SDIF + i][0] = b[VQ_SDIF + i][1] = b[VQ_SDIF + i][2] = 0.0f;
            b[VQ_SSPC + i][0] = b[VQ_SSPC + i][1] = b[VQ_SSPC + i][2] = 0.0f;
            if (first >= 0) { b[VQ_SPOS + i][0] = b[VQ_SPOS + first][0]; b[VQ_SPOS + i][1] = b[VQ_SPOS + first][1]; b[VQ_SPOS + i][2] = b[VQ_SPOS + first][2]; }
            else b[VQ_SPOS + i][0] = b[VQ_SPOS + i][1] = b[VQ_SPOS + i][2] = 0.0f;
            b[VQ_SAXIS + i][0] = b[VQ_SAXIS + i][1] = b[VQ_SAXIS + i][2] = 0.0f;
            b[VQ_SI][i] = 1.0f; b[VQ_SJ][i] = 0.0f; b[VQ_SB][i] = 0.0f;
        }
    }
    if (b[VQ_EXTRA][2] > 0.0f)
        for (i = 0; i < 3; i++) {
            if (nz3(b[VQ_PTDIF + i]) || nz3(b[VQ_PTSPC + i]) || b[VQ_PB][i] != 0.0f)
                continue;
            b[VQ_PTDIF + i][0] = b[VQ_PTDIF + i][1] = b[VQ_PTDIF + i][2] = 0.0f;
            b[VQ_PTSPC + i][0] = b[VQ_PTSPC + i][1] = b[VQ_PTSPC + i][2] = 0.0f;
            b[VQ_PPOS + i][0] = b[VQ_PPOS + i][1] = b[VQ_PPOS + i][2] = 0.0f;
            b[VQ_PB][i] = 0.0f;
        }
}

/* shadow blocks (caster 6, receiver 7): the programs read q8-11 (WS), the caster colour q16 (caster), LIP q19-22, the shadow colour q23 and the fog q24 (receiver) and the view qwords the HLE sets;
 * every other qword of the block is a copy of whatever the header packet left in VU memory there (the header is built for the main programs) and is cleared. */
static void canon_shadow(float (*b)[4], uint32_t cls)
{
    uint32_t q, k;
    for (q = 0; q < 25; q++) {
        int keep = (q >= 8 && q <= 11) || (cls == 6 ? q == 16 : (q >= 19 && q <= 24));
        if (!keep)
            for (k = 0; k < 4; k++) b[q][k] = 0.0f;
    }
}

/* task 6.23 canon check (ZERO_CANON_CHECK=1, tests): every block built in canonical form is also run, with its raw twin, through the reference shader (vu1sw.c) on 16 fixed vertices; the outputs must be
 * bit-identical: the canonical form changes no vertex the reference computes. Counters printed at exit. */
static void canon_check(const float (*raw)[4], const float (*b)[4], uint32_t cls)
{
    uint32_t i, x = 12345u, bad = 0;
    const uint32_t fam = (cls >> 1) == 2 ? BK_FAM_PRESET : BK_FAM_LIT;
    for (i = 0; i < 128; i++) {
        float pos[3], nrm[3], st[2], baked[3], l;
        Vu1SwOut a, c;
        uint32_t k;
#define NXT() (x = x * 1664525u + 1013904223u, (float)(int32_t)(x >> 8) / 8388608.0f)
        for (k = 0; k < 3; k++) { pos[k] = NXT() * ((i & 1) ? 4096.0f : 400.0f); nrm[k] = NXT(); baked[k] = (NXT() + 1.0f) * 120.0f; }
        st[0] = NXT(); st[1] = NXT();
        l = nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2];
        if (l > 0.0f) { l = 1.0f / sqrtf(l); nrm[0] *= l; nrm[1] *= l; nrm[2] *= l; }
        memset(&a, 0, sizeof a); memset(&c, 0, sizeof c);
        if (cls < 6) { vu1sw_main((const BkUniMain *)raw, fam, pos, nrm, st, baked, 0, &a); vu1sw_main((const BkUniMain *)b, fam, pos, nrm, st, baked, 0, &c); }
        else if (cls == 6) { vu1sw_caster((const BkUniShadow *)raw, pos, st, &a); vu1sw_caster((const BkUniShadow *)b, pos, st, &c); }
        else { vu1sw_receiver((const BkUniShadow *)raw, pos, &a); vu1sw_receiver((const BkUniShadow *)b, pos, &c); }
        if (memcmp(&a, &c, sizeof a)) bad++;
    }
    cc_n++;
    if (bad) { cc_bad++; if (cc_bad <= 5) plat_log("canon check: class %u block differs in %u of 128 reference vertices\n", (unsigned)cls, (unsigned)bad); }
}

/* class: 0..5 main (no_lw * 2 + (sense < 0)), 6 caster, 7 receiver. Built from P (generation cached). Returns bytes. */
static uint32_t build_uniforms(uint32_t cls, const RenderView *rv, uint8_t **out)
{
    UniCache *c = &V.uc[cls];
    float view[6] = { rv->ox, rv->oy, rv->kx, rv->ky, rv->kz, (float)rv->fogcol };
    uint32_t main_ = cls < 6, nq = main_ ? BK_UNI_MAIN_QW : BK_UNI_SHADOW_QW, q, k;
    float (*b)[4];
    uint32_t vq0 = main_ ? VQ_VIEW0 : VQ_SVIEW0;

    *out = c->blk[c->cur];
    if (c->valid && c->gen == V.gen && words_eq(c->view, view, sizeof view))
        return nq * 16u;
    c->cur = (V.ob.open && V.ob.uni_class == cls && V.ob.ublk == c->blk[c->cur ^ 1]) ? c->cur : c->cur ^ 1;     /* the block the open batch does not read */
    b = (float (*)[4])c->blk[c->cur];
    *out = c->blk[c->cur];
    for (q = 0; q < (main_ ? 67u : 25u); q++)
        for (k = 0; k < 4; k++)
            b[q][k] = fl(V.P[q][k]);
    b[VQ_EXTRA][0] = ifl(V.P[VQ_EXTRA][0]); b[VQ_EXTRA][1] = ifl(V.P[VQ_EXTRA][1]); b[VQ_EXTRA][2] = ifl(V.P[VQ_EXTRA][2]); b[VQ_EXTRA][3] = 0;
    for (k = 0; k < 4; k++)
        b[3][k] = b[4][k] = 0.0f;                               /* GIF templates: PRIM is applied through the GS state, not the shader */
    b[VQ_FOGCOL][0] = (float)(rv->fogcol & 0xffu); b[VQ_FOGCOL][1] = (float)((rv->fogcol >> 8) & 0xffu); b[VQ_FOGCOL][2] = (float)((rv->fogcol >> 16) & 0xffu);
    if (main_) {
        b[6][0] = b[6][1] = b[6][2] = b[6][3] = b[7][0] = b[7][1] = b[7][2] = b[7][3] = 0.0f;
        b[VQ_INFO][0] = (cls >> 1) == 1 ? 1.0f : 0.0f; b[VQ_INFO][1] = (cls & 1) ? -1.0f : 1.0f; b[VQ_INFO][2] = (cls >> 1) == 2 ? 1.0f : 0.0f; b[VQ_INFO][3] = 0.0f;
    } else {
        b[VQ_INFO][0] = b[VQ_INFO][1] = b[VQ_INFO][2] = b[VQ_INFO][3] = 0.0f;
        for (k = 0; k < 4; k++) {
            if (cls == 6) b[VQ_CASTCOL][k] = ifl(V.P[VQ_CASTCOL][k]);
            else b[VQ_SHCOL][k] = ifl(V.P[VQ_SHCOL][k]);
        }
        if (cls == 6)
            for (k = 0; k < 4; k++)
                b[VQ_LIP + k][0] = b[VQ_LIP + k][1] = b[VQ_LIP + k][2] = b[VQ_LIP + k][3] = 0.0f, b[VQ_FOG][k] = 0.0f;
        for (q = 5; q < 8; q++)
            b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
    }
    b[vq0][0] = rv->ox; b[vq0][1] = rv->oy; b[vq0][2] = 0.0f; b[vq0][3] = 0.0f;
    b[vq0 + 1][0] = rv->kx; b[vq0 + 1][1] = rv->ky; b[vq0 + 1][2] = rv->kz; b[vq0 + 1][3] = 0.0f;
    if (main_) {
        /* canonical form: qwords the selected program path never reads are cleared, so stale data from a previous model does not split batches */
        int spot = b[VQ_EXTRA][1] > 0.0f, point = b[VQ_EXTRA][2] > 0.0f;
        for (q = VQ_CM; q < VQ_CM + 4; q++)                    /* guard band clip matrix: the PICA clips in hardware (oracle only, see Vu1BatchInfo.cm) */
            b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
        if (!spot)
            for (q = VQ_SPOS; q < VQ_PPOS; q++) b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
        if (!spot)
            for (q = VQ_SB; q < VQ_PB; q++) b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
        if (!point) {
            for (q = VQ_PPOS; q < VQ_AMB; q++) b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
            for (q = VQ_PB; q < 67; q++) b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
        }
        if (!spot && !point) {
            for (q = VQ_ROT; q < VQ_ROT + 3; q++) b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
            if ((cls >> 1) == 2)                                  /* presets: LW is only used for the light positions */
                for (q = VQ_LW; q < VQ_LW + 4; q++) b[q][0] = b[q][1] = b[q][2] = b[q][3] = 0.0f;
        }
    }
    if (V.canon) {
        float (*raw)[4] = 0;
        if (cc_on == 2) cc_on = getenv("ZERO_CANON_CHECK") && atoi(getenv("ZERO_CANON_CHECK")) ? 1 : 0;
        if (cc_on) { raw = (float (*)[4])(ALLOC_INJ("vu1hle.canon_raw") ? 0 : malloc(nq * 16u)); if (raw) memcpy(raw, b, nq * 16u); else ALLOC_FAIL("vu1hle.canon_raw", nq * 16u); }   /* ZERO_CANON_CHECK only: this call is not checked */
        main_ ? canon_main(b) : canon_shadow(b, cls);
        if (raw) { canon_check((const float (*)[4])raw, (const float (*)[4])b, cls); free(raw); }
    }
    c->gen = V.gen; c->valid = 1; memcpy(c->view, view, sizeof view);
    return nq * 16u;
}

/* ---------------------------------------------------------------- batch emission (draw ordering, batching) */
static void flush_cached(void);
static const uint8_t *open_uni(const Open3D *o) { return o->ublk; }
static void flush_open(void)
{
    Open3D *o = &V.ob;
    BkFrameBuf *fb = render_fb();
    uint32_t b, tris = 0, draws = 0, *cur = render_idx_cursor();
    if (!o->open)
        return;
    o->open = 0;
    if (o->cached) {
        flush_cached();
        return;
    }
    for (b = 0; b < o->nbuckets; b++) {
        Bucket *k = &o->bk[b];
        uint32_t first = *cur;
        if (!k->n)
            continue;
        memcpy(fb->idx + first, bucket_idx[b], k->n * sizeof(uint16_t));
        *cur += k->n;
        bk_set_state(&k->st);
        if (!draws)
            bk_set_uniforms(open_uni(o), o->nuni);
        bk_draw3d(first, k->n, o->v_off, o->nv);
        draws++; tris += k->n / 3;
    }
    V.st.draws += draws;
    V.f_draws += draws;
    if (draws)
        render_3d_issued(draws, tris);
}
int vu1hle_is_open(void) { return V.ob.open; }
int vu1hle_oracle_force(void) { return V.oracle && V.force; }
void vu1hle_flush(void)
{
    if (V.ob.open) {
        V.st.breaks[VU1B_2D]++; V.f_breaks[VU1B_2D]++;
        flush_open();
    }
}

static void sk_sweep(void);
static void mesh_purge_knob(void);
void vu1hle_frame_begin(void)
{
    if (!V.init)
        init_once();
    if (V.stats_file && V.frame_active) {
        uint32_t i;
        fprintf(V.stats_file, "%u %u %u %u %u %u %u", (unsigned)V.frame_no, (unsigned)V.f_mscal, (unsigned)V.f_draws, (unsigned)V.f_tris, (unsigned)V.f_verts,
                (unsigned)V.f_vbytes, (unsigned)V.f_ibytes);
        for (i = 0; i < VU1_BREAKS; i++)
            fprintf(V.stats_file, " %u", (unsigned)V.f_breaks[i]);
        fprintf(V.stats_file, " %u", (unsigned)V.f_strips);
        fprintf(V.stats_file, " %u", (unsigned)V.f_floor);
        for (i = 1; i < VU1E_COUNT; i++)
            fprintf(V.stats_file, " %u", (unsigned)V.f_ent[i]);
        fputc('\n', V.stats_file);
    }
    V.frame_no++;
    mesh_purge_knob();
    V.frame_v_off = 0;
    V.f_mscal = V.f_draws = V.f_tris = V.f_verts = V.f_vbytes = V.f_ibytes = 0;
    memset(V.f_breaks, 0, sizeof V.f_breaks);
    V.f_strips = 0; memset(V.f_ent, 0, sizeof V.f_ent); V.f_floor = 0; memset(V.floor_set, 0, sizeof V.floor_set);
    V.frame_active = 0;
    V.ob.open = 0;
    sk_sweep();
}

/* ---------------------------------------------------------------- decode one batch */
typedef struct Dec {
    uint16_t strip_len[MAXSTRIP];
    uint8_t marker[MAXSLOT];
    uint16_t tri[MAXSLOT * 3];      /* slot indices in original strip order */
    uint8_t trik[MAXSLOT];          /* parity k of the triangle within its strip */
    uint32_t nstrips, nslots, ntri, flat;
    uint64_t tex0;
    float snrm[MAXSTRIP][3];        /* receiver flat strips: facet normal of the first three vertices (the facing test input) */
    uint16_t sntri[MAXSTRIP];       /* triangles (degenerate ones included) the strip contributed to tri[] */
} Dec;
static Dec D;

static int bad(uint32_t entry, const char *why, uint32_t a)
{
    V.st.bad_batch++;
    once(0x4000u + entry * 64 + (uint32_t)why[0], why, entry, a);
    return 0;
}

static inline uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

typedef struct Hdr { uint32_t A, A2, nm, flat, vnum, tex0_ok; } Hdr;
static Hdr H;

/* header at TOPS+0, vertex count, strip layout, TEX0 A+D packet */
static int parse_hdr(uint32_t entry)
{
    const EntryInfo *ei = &EI[entry];
    uint32_t h[4], type;
    if (!get4(0, h))
        return bad(entry, "no header at TOPS+0", 0);
    type = h[0]; H.A = h[1]; H.A2 = h[2]; H.nm = h[3];
    if (H.A2 < 1 || H.A < H.A2 || H.A >= 464u || H.nm == 0 || H.nm > MAXSTRIP)
        return bad(entry, "bad header", H.A << 16 | H.nm);
    H.flat = ei->preset && (type == 0x32 || type == 0x30);
    if (H.flat) {
        if (H.A2 < 1 + H.nm) return bad(entry, "bad flat header", H.A2);
        H.vnum = H.A2 - 1 - H.nm;
    } else
        H.vnum = (H.A2 - 1) / 2;
    if (H.vnum == 0 || H.vnum > MAXSLOT)
        return bad(entry, "vertex count out of range", H.vnum);
    H.tex0_ok = 0;
    if (ei->textured && H.A != H.A2) {                    /* TEX0_1 A+D packet at A2 (absent when the material did not change: A == A2) */
        uint32_t t[4];
        if (H.A == H.A2 + 2 && get4((int32_t)H.A2 + 1, t) && t[2] == 0x06) {
            D.tex0 = (uint64_t)t[0] | (uint64_t)t[1] << 32;
            H.tex0_ok = 1;
        } else {
            if (getenv("ZERO_VU1_DEBUG")) plat_log("vu1hle: dbg entry %s A=%u A2=%u nm=%u t=%08x %08x %08x %08x\n", ei->name, H.A, H.A2, H.nm, t[0], t[1], t[2], t[3]);
            return bad(entry, "no TEX0 A+D packet at A2", H.A2);
        }
    }
    return 1;
}

/* Fill the vertex array `vb` (H.vnum slots) and the strip structure. Returns 1 if the batch is understood. */
static int decode_body(uint32_t entry, uint8_t *vb)
{
    const EntryInfo *ei = &EI[entry];
    uint32_t nm = H.nm, vnum = H.vnum, s, g = 0, stride = bk_vtx3_stride(ei->family), sf = stride / 4, perslot = ei->textured ? 3u : 2u;
    uint32_t stoff = (ei->family == BK_FAM_LIT || ei->family == BK_FAM_PRESET) ? 6u : 3u;     /* float offset of ST in the vertex */
    int has_nrm = ei->family == BK_FAM_LIT || ei->family == BK_FAM_PRESET;
    int32_t a;
    float flatn[MAXSTRIP][3];
    float *pb = (float *)vb;

    D.flat = H.flat; D.nstrips = nm; D.nslots = 0; D.ntri = 0;
    zero_words(vb, vnum * stride);
    if (H.flat) {
        if (!gather(1 + (int32_t)nm, 1, vnum, 3, pb, sf)) return bad(entry, "flat positions missing", vnum);
        if (!gather(1, 1, nm, 3, flatn[0], 3)) return bad(entry, "flat normals missing", nm);
    } else {
        if (!gather(1, 2, vnum, 3, pb, sf)) return bad(entry, "positions missing", vnum);
        if (has_nrm && !gather(2, 2, vnum, 3, pb + 3, sf)) return bad(entry, "normals missing", vnum);
    }
    a = (int32_t)H.A;
    for (s = 0; s < nm; s++) {
        uint32_t tag[4], n, k;
        float *dst = pb + (size_t)g * sf;
        if (!get4(a, tag))
            return bad(entry, "strip tag missing", (uint32_t)a);
        n = tag[0] & 0x7fffu;
        if (n == 0 || g + n > vnum)
            return bad(entry, "strip length exceeds the vertex count", n);
        D.strip_len[s] = (uint16_t)n;
        for (k = 0; k < n; k++)
            D.marker[g + k] = 0;
        if (ei->textured) {
            if (ei->family == BK_FAM_RECEIVER) {              /* ST is not an attribute of the receiver (uv = LIP * p); only the restart marker matters */
                float st[2 * 256];
                if (!gather(a + 1, 3, n, 2, st, 2)) return bad(entry, "ST missing", (uint32_t)a);
                for (k = 0; k < n; k++)
                    D.marker[g + k] = bits(st[2 * k + 1]) == 1u;
            } else {
                if (!gather(a + 1, 3, n, 2, dst + stoff, sf)) return bad(entry, "ST missing", (uint32_t)a);
                for (k = 0; k < n; k++)
                    D.marker[g + k] = bits(dst[k * sf + stoff + 1]) == 1u;
            }
        }
        if (ei->family == BK_FAM_PRESET) {
            float *bk = dst + 8;
            if (!gather(a + (ei->textured ? 2 : 1), perslot, n, 3, bk, sf))
                return bad(entry, "baked colour missing", (uint32_t)a);
            for (k = 0; k < n; k++)
                if (bits(bk[k * sf]) == 1u)
                    D.marker[g + k] = 1;
        } else if (ei->family == BK_FAM_RECEIVER) {
            float bk[3 * 256];
            if (gather(a + 2, perslot, n, 3, bk, 3))
                for (k = 0; k < n; k++)
                    if (bits(bk[3 * k]) == 1u)
                        D.marker[g + k] = 1;
        }
        if (H.flat && has_nrm)
            for (k = 0; k < n; k++) {
                float *nv = dst + k * sf + 3;
                nv[0] = flatn[s][0]; nv[1] = flatn[s][1]; nv[2] = flatn[s][2];
            }
        for (k = 2; k < n; k++)                              /* restart marker: the microcode copies the vertex two slots back into the marker slot, sets ADC */
            if (D.marker[g + k])
                memcpy(dst + k * sf, dst + (k - 2) * sf, stride);
        g += n;
        a += 1 + (int32_t)(perslot * n);
        if (a > 464 + 8) return bad(entry, "strips run past the buffer", (uint32_t)a);
    }
    if (g != vnum)
        return bad(entry, "strip lengths do not add up to the vertex count", g << 16 | vnum);
    D.nslots = g;
    return 1;
}

/* triangles: every window of three slots of a strip that has no marker slot; the receiver facing test per strip */
static inline float lip_dot(float nx, float ny, float nz) { return fl(V.P[VQ_LIP][3]) * nx + fl(V.P[VQ_LIP + 1][3]) * ny + fl(V.P[VQ_LIP + 2][3]) * nz; }

/* nodrop: do not apply the receiver facing test (the cached conversion keeps every strip and the normals; flush time applies the test with the then current LIP) */
static void build_tris(uint32_t entry, const uint8_t *vb, int nodrop)
{
    const EntryInfo *ei = &EI[entry];
    uint32_t s, g = 0, k, stride = bk_vtx3_stride(ei->family);
    D.ntri = 0;
    for (s = 0; s < D.nstrips; s++) {
        uint32_t n = D.strip_len[s];
        int drop = 0;
        D.snrm[s][0] = D.snrm[s][1] = D.snrm[s][2] = 0.0f;
        if (ei->family == BK_FAM_RECEIVER && D.flat && n >= 3) {
            /* sgsuvs DPS flat (type 0x32): facet normal of the first three vertices dotted with row 3 of LIP, whole strip dropped unless negative
             * (measured against vu1ref, docs 3.2); smooth receivers have a different per-triangle test that is not reproduced */
            const float *p0 = (const float *)(vb + (size_t)g * stride), *p1 = (const float *)(vb + (size_t)(g + 1) * stride), *p2 = (const float *)(vb + (size_t)(g + 2) * stride);
            float a[3] = { p0[0] - p1[0], p0[1] - p1[1], p0[2] - p1[2] }, b[3] = { p1[0] - p2[0], p1[1] - p2[1], p1[2] - p2[2] };
            float nx = a[1] * b[2] - a[2] * b[1], ny = a[2] * b[0] - a[0] * b[2], nz = a[0] * b[1] - a[1] * b[0];
            D.snrm[s][0] = nx; D.snrm[s][1] = ny; D.snrm[s][2] = nz;
            drop = nodrop ? 0 : !(lip_dot(nx, ny, nz) < 0.0f);
        }
        D.sntri[s] = 0;
        if (!drop)
            for (k = 0; k + 2 < n; k++) {
                uint32_t i = g + k;
                D.tri[D.ntri * 3] = (uint16_t)i; D.tri[D.ntri * 3 + 1] = (uint16_t)(i + 1); D.tri[D.ntri * 3 + 2] = (uint16_t)(i + 2);
                D.trik[D.ntri] = (uint8_t)((k & 1) | (D.marker[i + 2] ? 2u : 0u));      /* bit 1: (k-2, k-1, k) with k a marker slot is degenerate */
                D.ntri++; D.sntri[s]++;
            }
        g += n;
    }
}

static uint32_t cull_of(uint32_t entry)
{
    float c = fl(V.P[VQ_CULL][0]);
    const EntryInfo *ei = &EI[entry];
    int sense = ei->sense;
    if (ei->family == BK_FAM_CASTER || c == 0.0f)
        return BK_CULL_NONE;
    /* keep iff cull * s_k * cross <= 0 (sense +1): drop the triangles with cull*cross' > 0 where cross' has the winding of the strip's first triangle.
     * cross > 0 in y-down pixels = clockwise. */
    return (c > 0.0f) == (sense > 0) ? BK_CULL_CW : BK_CULL_CCW;
}

static void note_break(uint32_t why)
{
    V.st.breaks[why]++; V.f_breaks[why]++;
}

static inline int st_eq(const BkState *a, const BkState *b)
{
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    uint32_t i;
    for (i = 0; i < sizeof(BkState) / 4; i++)
        if (x[i] != y[i])
            return 0;
    return 1;
}

/* Join the batch (class cls, state st, vnum vertices) to the open batch or start a new one. Batching rule: docs 3.2 section 5.
 * Returns the texture bucket and the first vertex of the batch inside the open batch's vertex range. */
static void batch_join(uint32_t cls, uint32_t nuni, const BkState *st, uint32_t vnum, int cached, uint32_t *bucket, uint32_t *base_v)
{
    Open3D *o = &V.ob;
    const uint8_t *uni = V.uc[cls].blk[V.uc[cls].cur];
    BkState rest;
    uint32_t bi = 0;

    if (o->open && o->cached == cached && o->last_ok && st_eq(st, &o->last_st) && o->uni_class == cls && o->nuni == nuni && o->nv + vnum <= 65535u &&
        (!cached || o->nub < MAXUB) && o->bk[o->last_bucket].n + vnum * 3 <= BUCKET_IDX && (o->ublk == uni || words_eq(o->ublk, uni, nuni)) && !V.dbg) {
        *bucket = o->last_bucket;                          /* the same state as the batch before and the same uniform block: same bucket */
        *base_v = o->nv;
        return;
    }
    rest = *st;
    if (V.dbg) {                                           /* diagnostics: distinct (uniform block, state) pairs of the frame = floor of any batching that keeps order only between equal pairs */
        uint32_t h = 2166136261u, i2;
        for (i2 = 0; i2 < nuni; i2++) h = (h ^ uni[i2]) * 16777619u;
        for (i2 = 0; i2 < sizeof *st; i2++) h = (h ^ ((const uint8_t *)st)[i2]) * 16777619u;
        h |= 1;
        for (i2 = h & 2047; V.floor_set[i2] && V.floor_set[i2] != h; i2 = (i2 + 1) & 2047) ;
        if (!V.floor_set[i2]) { V.floor_set[i2] = h; V.f_floor++; }
    }
    /* batching: continue the open batch (new texture buckets allowed for opaque draws) or start a new one */
    rest.texture = 0; rest.tev = 0; rest.filter_min = rest.filter_mag = 0; rest.wrap_s = rest.wrap_t = 0;
    rest.wrap_region[0] = rest.wrap_region[1] = rest.wrap_region[2] = rest.wrap_region[3] = 0;
    if (o->open && o->cached != cached) {                  /* mode change inside a frame (tests): close the old kind */
        flush_open();
    }
    if (o->open) {
        int same_uni = o->uni_class == cls && o->nuni == nuni && (o->ublk == uni || words_eq(o->ublk, uni, nuni));
        int same_rest = st_eq(&o->rest, &rest);
        int fits = o->nv + vnum <= 65535u && (!cached || o->nub < MAXUB);
        int tex_found = 0;
        if (same_uni && same_rest && fits) {
            for (bi = 0; bi < o->nbuckets; bi++)
                if (st_eq(&o->bk[bi].st, st)) { tex_found = 1; break; }
            if (!tex_found && !(o->reorder && o->nbuckets < MAXBUCKET)) {
                note_break(VU1B_TEXTURE);
                flush_open();
            }
        } else {
            uint32_t why = !fits ? VU1B_SIZE : o->rest.family != rest.family ? VU1B_FAMILY : !same_uni ? VU1B_UNIFORM : VU1B_STATE;
            if (why == VU1B_UNIFORM && o->uni_class != cls) V.dbg_uni[15]++;
            note_break(why);
            flush_open();
        }
    } else
        note_break(VU1B_FIRST);
    for (;;) {
        if (!o->open) {
            o->open = 1; o->cached = cached; o->rest = rest; o->uni_class = cls; o->ublk = uni; o->nuni = nuni;
            o->v_off = V.frame_v_off; o->nv = 0; o->nbuckets = 0; o->nidx_total = 0; o->nub = 0; o->last_ok = 0;
            o->reorder = st->blend == BK_BLEND_OFF && st->depth_func != BK_DEPTH_ALWAYS && st->depth_func != BK_DEPTH_NEVER && st->depth_write;
        }
        for (bi = 0; bi < o->nbuckets; bi++)
            if (st_eq(&o->bk[bi].st, st))
                break;
        if (bi == o->nbuckets) {
            o->bk[bi].st = *st; o->bk[bi].n = 0; o->nbuckets++;
        }
        if (o->bk[bi].n + vnum * 3 <= BUCKET_IDX)
            break;
        note_break(VU1B_SIZE);
        flush_open();
    }
    *bucket = bi;
    *base_v = o->nv;
    o->last_st = *st; o->last_bucket = bi; o->last_ok = 1;
}

/* ================================================================ task 6.4: converted batches and persistent meshes
 * Batch cache: the converted form of a batch (one MSCAL: vertices of the family format + triangle list indices relative to the batch) is kept in `BEnt` under the
 * batch's identity.
 *  - LIT and CASTER batches (characters and objects: their data changes, moves between buffers and comes back) are identified by their content: the layout of
 *    the descriptors plus a hash of every input word, no address. A hit needs no further check.
 *  - PRESET and RECEIVER batches (room geometry: static) are identified by layout + source addresses. A hit is validated by a sparse sample (first, middle, last word
 *    of each descriptor) against the sample taken at conversion; an entry younger than M.young validated hits is validated by the hash of every word instead, and
 *    every M.rot-th frame an entry is fully reconverted and compared (rotating full compare). Mode 2 reconverts and compares every time, mode 3 does that as a shadow
 *    check that only counts differences.
 *  - Receiver strips: the facing test input (row 3 of LIP) changes every frame, so the cached indices keep every strip with its facet normal; the test is applied when
 *    the batch joins the open unit and the kept strips are part of the unit's identity.
 * Persistent meshes: a flushed unit (the vertices and per-bucket indices of one open batch) whose batches are all `stable` (a validated repeat of an earlier
 * frame) is created once in the backend (bk_mesh_create) under the list of its batch ids and kept strips; a later unit with the same list is drawn by reference.
 * Docs: docs/phase6/6.4-persistent-meshes.md. */
#define ENT_MAX 4096u
#define ENT_HASH 8192u
#define MESH_MAX 1024u
#define MESH_HASH 2048u
#define ENT_BYTES_MAX (5u << 19)                 /* 2.5 MiB of heap */
#define MESH_BYTES_MAX (3u << 20)

typedef struct BEnt {
    uint64_t akey, tex0, fh;               /* fh: hash of all input words (valid while the entry is young) */
    uint32_t id, samp, last;               /* id 0 = free slot */
    uint8_t *data;                         /* vnum vertices, ni indices, (lipdep) the strip tail, see tail_off() */
    uint32_t dbytes;                       /* allocated size of data */
    uint16_t vnum, ni, nstrips, nxt;       /* nxt: next slot + 1 in the hash chain */
    uint8_t entry, tex0_ok, stable, lipdep;   /* lipdep: receiver flat strips, the facing test is applied per use */
    uint8_t hits;                          /* validated hits since the last conversion (saturating): fewer than M.young: still validated by the hash of all words */
    uint8_t skin, prog;                    /* task 6.25: an entry of a native=3 skin record (keyed by mesh and vertex generation, not by content); prog: the microprogram it was converted for */
    uint32_t sgen;                         /* ... and that generation */
} BEnt;
#define VT_N 1024u
#define VO_N 1024u
#define VOL_ARENA (96u << 10)
typedef struct VTrk {
    uint64_t id, fh;                       /* id: layout + source addresses of the batch (0 = free slot); fh: hash of all words at the last hashed frame */
    uint32_t probe;                        /* frame of the last hashed frame */
    uint8_t chg;                           /* consecutive hashed frames whose words differed from the frame before (saturating) */
} VTrk;
typedef struct VOrd { uint32_t a, frame, n; } VOrd;
typedef struct Conv {
    uint64_t tex0;
    uint16_t vnum, ni, nstrips;
    uint8_t tex0_ok, lipdep;
    uint8_t data[MAXSLOT * 44 + MAXSLOT * 3 * 2 + MAXSTRIP * 14 + 64];
} Conv;
typedef struct Mesh {
    uint64_t key;
    uint32_t *idb;                         /* per batch: id << 4 | bucket, kept strips (3 words) */
    BkMesh h;
    uint32_t nidb, last, bytes;
    uint16_t nxt;                          /* next slot + 1 in the hash chain; free slots chain through nxt */
    uint8_t used;
} Mesh;
static struct {
    BEnt ent[ENT_MAX];
    uint16_t ehead[ENT_HASH];
    uint32_t efree, ehand, ent_bytes, ent_peak, ent_live;
    Mesh mesh[MESH_MAX];
    uint16_t mhead[MESH_HASH];
    uint32_t mfree, mesh_bytes, mesh_peak, mesh_live;
    uint32_t idseq, rot, young, purge_n;     /* purge_n: test knob ZERO_MESH_PURGE=N, every N frames vu1hle_mesh_purge */
    uint8_t *zomb[MAXUB + 2];
    uint32_t nzomb;
    /* task 6.10: volatile batches (content classes whose words change every frame): see mscal_cached */
    VTrk vt[VT_N];
    VOrd vo[VO_N];
    uint32_t vol_n, vol_m, vol_used;       /* vol_n: consecutive changed frames that make a batch volatile (0 = off); vol_m: frames between re-probes; vol_used: bytes of vol_arena in use by the open unit */
    uint8_t vol_arena[VOL_ARENA] __attribute__((aligned(16)));
    Conv cv;
    int mode, inited, stats;               /* stats: ZERO_MESH_STATS=1 counts bytes and units of the room window (costs about 3 % of stage (d)); mode: 0 off, 1 on, 2 full compare every time, 3 on + shadow check */
    struct { uint32_t batches, hit, miss_new, miss_sample, convs, shadow, stale, rot_checks, rot_bad, nocache, ent_evict;
             uint32_t last_room_frame;
             uint64_t b_hash, b_samp, b_conv_in, b_conv_out, b_emit, b_mesh, room_batches, room_frames, room_conv, room_units, room_units_mesh, room_draws;
             uint32_t descs, fam_batch[5], fam_hit[5], fam_conv[5], fam_vol[5], vol, vol_probe, vol_over;
             uint64_t fam_hash_b[5], fam_conv_b[5], fam_vol_b[5];
             uint32_t units, units_mesh, units_legacy, units_unstable, mesh_create, mesh_evict, mesh_budget_fail; } st;
} M;

/* statistics window: room 1 of the standard script, ticks 1300..9999 (docs/phase6/6.4) */
static inline int in_room_window(void) { uint32_t t; if (!M.stats) return 0; t = render_tick(); return t >= 1300 && t <= 9999; }

static void mesh_init(void)
{
    const char *e;
    uint32_t i;
    M.inited = 1;
    e = getenv("ZERO_MESH");
    M.mode = e && *e ? atoi(e) & 3 : 1;
    e = getenv("ZERO_MESH_ROT");
    M.rot = e && *e ? (uint32_t)atoi(e) : 128u;
    if (!M.rot) M.rot = 1;
    e = getenv("ZERO_MESH_YOUNG");
    M.young = e && *e ? (uint32_t)atoi(e) : 32u;
    if (M.young > 255) M.young = 255;
    M.stats = getenv("ZERO_MESH_STATS") != 0;
    e = getenv("ZERO_MESH_VOL");
    M.vol_n = e && *e ? (uint32_t)atoi(e) : 3u;
    if (M.vol_n > 255) M.vol_n = 255;
    e = getenv("ZERO_MESH_PURGE");
    M.purge_n = e && *e ? (uint32_t)atoi(e) : 0u;
    e = getenv("ZERO_MESH_VOLM");
    M.vol_m = e && *e ? (uint32_t)atoi(e) : 32u;
    if (!M.vol_m) M.vol_m = 1;
    for (i = 0; i < ENT_MAX; i++) { M.ent[i].nxt = (uint16_t)M.efree; M.efree = i + 1; }   /* free list through nxt, slot + 1 */
    for (i = 0; i < MESH_MAX; i++) { M.mesh[i].nxt = (uint16_t)M.mfree; M.mfree = i + 1; }
}

static void ent_unlink(BEnt *e)
{
    uint32_t h = (uint32_t)(e->akey ^ e->akey >> 32) & (ENT_HASH - 1), i = M.ehead[h];
    uint16_t *pp = &M.ehead[h];
    while (i) {
        BEnt *c = &M.ent[i - 1];
        if (c == e) { *pp = c->nxt; return; }
        pp = &c->nxt; i = c->nxt;
    }
}

static void ent_free(BEnt *e)
{
    ent_unlink(e);
    if (e->data) {
        M.ent_bytes -= e->dbytes;
        if (e->last == V.frame_no && V.ob.open && M.nzomb < MAXUB + 2) M.zomb[M.nzomb++] = e->data; else free(e->data);
    }
    M.ent_live--;
    memset(e, 0, sizeof *e);
    e->nxt = (uint16_t)M.efree; M.efree = (uint32_t)(e - M.ent) + 1;
}

static BEnt *ent_find(uint64_t akey)
{
    uint32_t i = M.ehead[(uint32_t)(akey ^ akey >> 32) & (ENT_HASH - 1)];
    while (i) {
        BEnt *e = &M.ent[i - 1];
        if (e->akey == akey) return e;
        i = e->nxt;
    }
    return 0;
}

/* a slot for a new entry: the free list, else an entry found by a clock sweep that was not used in this or the previous frame */
static BEnt *ent_alloc(uint64_t akey)
{
    BEnt *e;
    uint32_t h, tries;
    for (tries = 0; (!M.efree || M.ent_bytes > ENT_BYTES_MAX) && tries < ENT_MAX; tries++) {
        BEnt *c = &M.ent[M.ehand];
        M.ehand = (M.ehand + 1) % ENT_MAX;
        if (c->id && c->last + 2 <= V.frame_no) { ent_free(c); M.st.ent_evict++; }
    }
    if (!M.efree)
        return 0;
    e = &M.ent[M.efree - 1];
    M.efree = e->nxt;
    memset(e, 0, sizeof *e);
    e->akey = akey; e->id = 0;
    h = (uint32_t)(akey ^ akey >> 32) & (ENT_HASH - 1);
    e->nxt = M.ehead[h]; M.ehead[h] = (uint16_t)((e - M.ent) + 1);
    M.ent_live++;
    return e;
}

/* identity of the batch layout: entry point + every descriptor (size, destination relative to TOPS, VIF format and write state; nsrc follows from cl, wl and num),
 * plus the source address of every descriptor when `ptr`. Two 32 bit multiply lanes. Descriptors average 83 bytes and a batch has about 20, so this has to be cheap. */
typedef char gfx_unpack_layout_check[(offsetof(GfxUnpack, vn) == 12 && offsetof(GfxUnpack, flg) == 16 && offsetof(GfxUnpack, num) == 18 && offsetof(GfxUnpack, nsrc) == 20 &&
                                      offsetof(GfxUnpack, cl) == 22 && offsetof(GfxUnpack, wl) == 24) ? 1 : -1];
#define UW(u, off) (*(const uint32_t *)((const uint8_t *)(u) + (off)))
static uint64_t akey_of(const GfxMscal *m, uint32_t entry, int ptr)
{
    uint32_t s1 = 0, s2 = 0x9e3779b9u, s3 = 0, i;
    for (i = 0; i < m->nunp; i++) {
        const GfxUnpack *u = &m->unp[i];
        uint32_t p = ptr ? (u->src ? u->src : (uint32_t)(uintptr_t)u->data) : 0;
        uint32_t q = u->nbytes | (u->addr - m->tops) << 13 | (uint32_t)u->wl << 23;
        uint32_t w3 = UW(u, 12), w4 = UW(u, 16), w5 = UW(u, 20);                         /* vn vl usn masked / flg mode num / nsrc cl */
        s1 += p;                                                                         /* no multiplies in the loop: sum, rotate-xor, rotate-xor-add */
        s2 = ((s2 >> 11 | s2 << 21) ^ q) + p;
        s3 = (s3 >> 7 | s3 << 25) ^ w3 ^ (w4 << 3) ^ (w5 >> 5);
        if (u->masked) {
            s3 = (s3 ^ u->mask) * 0x9e3779b1u;                                           /* task 6.9: the four steps unrolled (same value) */
            s3 = (s3 ^ u->row[0] ^ u->col[0] * 31u) * 0x9e3779b1u;
            s3 = (s3 ^ u->row[1] ^ u->col[1] * 31u) * 0x9e3779b1u;
            s3 = (s3 ^ u->row[2] ^ u->col[2] * 31u) * 0x9e3779b1u;
            s3 = (s3 ^ u->row[3] ^ u->col[3] * 31u) * 0x9e3779b1u;
        }
    }
    {
        uint32_t h1 = ((0x811c9dc5u ^ entry) * 0x9e3779b1u ^ s1) * 0x9e3779b1u, h2 = (0x85ebca6bu + entry + m->nunp) * 0x85ebca6bu;
        h1 = (h1 ^ s2) * 0x9e3779b1u; h1 = (h1 ^ s3) * 0x9e3779b1u;
        h2 = (h2 + s3) * 0x85ebca6bu; h2 = (h2 + s1 + s2) * 0x85ebca6bu;
        return (uint64_t)h2 << 32 | h1;
    }
}

/* identity of a batch for the volatile tracker (task 6.10): the layout without the row / col / mask values and without source addresses (the VIF writes them per batch and per
 * frame, and the descriptors of a MSCAL may have been moved into the HAL arena, so the addresses name nothing) plus the ordinal of this layout among the batches of the frame
 * (the n-th batch of a layout in a frame is the same model part in the next frame). A wrong association only costs speed, never output. */
static uint64_t vol_id_of(const GfxMscal *m, uint32_t entry)
{
    uint32_t a = (entry + 1u) * 0x9e3779b1u ^ m->nunp, i, ord;
    VOrd *o;
    for (i = 0; i < m->nunp; i++) {
        const GfxUnpack *u = &m->unp[i];
        a = ((a >> 9 | a << 23) ^ (u->nbytes | (u->addr - m->tops) << 13 | (uint32_t)u->wl << 23)) * 0x9e3779b1u;
        a ^= UW(u, 12) + UW(u, 16);                                   /* vn vl usn masked, flg mode num */
    }
    o = &M.vo[a & (VO_N - 1)];
    if (o->a == a && o->frame == V.frame_no) ord = o->n++;
    else { o->a = a; o->frame = V.frame_no; o->n = 1; ord = 0; }
    return ((uint64_t)a << 32 | (ord > 255 ? 255 : ord) << 1 | 1u) * 0x9e3779b97f4a7c15ull | 1u;
}

/* hash of every input word, 64 bits (task 6.50): two multiply lanes over all words, h = (ror(h, r) ^ w) * odd. The old lanes (rotate-xor chain, plain sum) were linear: equal xor changes in
 * words a multiple of 32 apart, and +d / -d changes, cancelled (a stale cloth mesh in ghost6k, docs/phase6/6.50-mesh-hash.md). UNPACK payloads are word aligned (they follow 32 bit VIF codes) */
static int pld_on(void)                              /* task 6.16 pld=0|1 (ZERO_PLD, default 1): PLD hints in the loops that read cold data */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_PLD"); v = e && *e ? atoi(e) != 0 : 1; }
    return v;
}

#define FH_K1 0x9e3779b1u
#define FH_K2 0x85ebca6bu
#define FH_K3 0xc2b2ae35u
#define FH_STEP(w) { h1 = ((h1 >> 13 | h1 << 19) ^ (w)) * FH_K1; h2 = ((h2 >> 19 | h2 << 13) ^ (w)) * FH_K2; }
/* two words per step: b * K3 does not depend on the state, so the dependent chain is one multiply per two words */
#define FH_PAIR(a, b) { h1 = ((h1 >> 13 | h1 << 19) ^ (a)) * FH_K1 + (b) * FH_K3; h2 = (((h2 >> 19 | h2 << 13) ^ (a)) * FH_K2) ^ (b); }
static inline uint32_t fh_fmix(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; return x ^ x >> 16; }   /* bijective */

uint64_t vu1hle_fullhash(const GfxMscal *m)
{
    uint32_t h1 = 0x9e3779b9u, h2 = 0x7f4a7c15u, i, k, tw = 0, lo;
    int pld = pld_on();
    for (i = 0; i < m->nunp; i++) {
        const uint32_t *d = (const uint32_t *)m->unp[i].data;
        uint32_t n = m->unp[i].nbytes >> 2;
        tw += n;
        if (pld) {                                    /* the first lines of the payload, and (below) three lines ahead of the one being read: the ARM11 has no hardware prefetch and a line costs about 0.3 us when cold */
            __builtin_prefetch(d); __builtin_prefetch(d + 8); __builtin_prefetch(d + 16);
#define HW4(o) { uint32_t a = d[o], b = d[(o) + 1], c = d[(o) + 2], e = d[(o) + 3]; FH_PAIR(a, b) FH_PAIR(c, e) }
            for (k = 0; k + 8 <= n; k += 8) {
                __builtin_prefetch(d + k + 24);
                HW4(k) HW4(k + 4)
            }
            if (k + 4 <= n) { HW4(k) k += 4; }
#undef HW4
            for (; k < n; k++) { uint32_t a = d[k]; FH_STEP(a) }
            continue;
        }
        for (k = 0; k + 4 <= n; k += 4) {
            uint32_t a = d[k], b = d[k + 1], c = d[k + 2], e = d[k + 3];
            FH_PAIR(a, b) FH_PAIR(c, e)
        }
        for (; k < n; k++) { uint32_t a = d[k]; FH_STEP(a) }
    }
    h1 ^= tw; h2 += tw * 0x2545f491u;                 /* the length: appended zero words change the value even where a lane would not move */
    lo = fh_fmix(h1);
    return (uint64_t)fh_fmix(h2 + lo) << 32 | lo;
}

/* sparse sample: first and last word of every descriptor (all words of descriptors up to 2 words) */
static uint32_t sample_of(const GfxMscal *m)
{
    uint32_t h = 2166136261u, i;
    for (i = 0; i < m->nunp; i++) {
        const uint32_t *d = (const uint32_t *)m->unp[i].data;
        uint32_t nw = m->unp[i].nbytes >> 2;
        if (nw)
            h = ((h >> 5 | h << 27) ^ d[0]) + d[nw - 1];
    }
    return h;
}

/* data layout of a conversion: vnum vertices, ni indices, and for receiver flat strips (lipdep) at tail_off(): u16 index count per strip (padded to 4 bytes), float normal[3] per strip */
static inline uint32_t tail_off(uint32_t vnum, uint32_t stride, uint32_t ni) { return vnum * stride + ((ni * 2u + 3u) & ~3u); }
static inline uint32_t conv_bytes(uint32_t vnum, uint32_t stride, uint32_t ni, uint32_t ns, uint32_t lipdep)
{
    return lipdep ? tail_off(vnum, stride, ni) + ((ns * 2u + 3u) & ~3u) + ns * 12u : vnum * stride + ni * 2u;
}

/* full conversion of the batch into *c (the same decode as the uncached path; indices relative to the batch) */
static int convert(const GfxMscal *m, uint32_t entry, Conv *c)
{
    uint32_t stride = bk_vtx3_stride(EI[entry].family), s, t = 0, ni = 0, lipdep;
    uint16_t *ib, *sc = 0;
    build_regions(m);
    if (!parse_hdr(entry))
        return 0;
    if (!decode_body(entry, c->data))
        return 0;
    lipdep = H.flat && EI[entry].family == BK_FAM_RECEIVER;
    build_tris(entry, c->data, (int)lipdep);
    ib = (uint16_t *)(c->data + (size_t)D.nslots * stride);
    if (lipdep)
        sc = (uint16_t *)(c->data + tail_off(D.nslots, stride, D.ntri * 3u));        /* provisional: moved below once ni is known */
    for (s = 0; s < D.nstrips; s++) {
        uint32_t j, n0 = ni;
        for (j = 0; j < D.sntri[s]; j++, t++) {
            uint32_t a0 = D.tri[t * 3], a1 = D.tri[t * 3 + 1], a2 = D.tri[t * 3 + 2];
            if (D.trik[t] & 2)
                continue;
            if (D.trik[t] & 1) { uint32_t x = a0; a0 = a1; a1 = x; }
            ib[ni++] = (uint16_t)a0; ib[ni++] = (uint16_t)a1; ib[ni++] = (uint16_t)a2;
        }
        if (lipdep) D.sntri[s] = (uint16_t)(ni - n0);          /* indices of the strip, degenerate triangles removed */
    }
    c->vnum = (uint16_t)D.nslots; c->ni = (uint16_t)ni; c->nstrips = (uint16_t)D.nstrips; c->lipdep = (uint8_t)lipdep;
    if (lipdep) {
        sc = (uint16_t *)(c->data + tail_off(D.nslots, stride, ni));
        memset(c->data + D.nslots * stride + ni * 2u, 0, tail_off(D.nslots, stride, ni) - (D.nslots * stride + ni * 2u));      /* padding: conv_same compares bytes */
        sc[D.nstrips] = 0;                                     /* the pad after an odd count */
        for (s = 0; s < D.nstrips; s++) sc[s] = D.sntri[s];
        memcpy(c->data + tail_off(D.nslots, stride, ni) + ((D.nstrips * 2u + 3u) & ~3u), D.snrm, D.nstrips * 12u);
    }
    c->tex0_ok = (uint8_t)H.tex0_ok; c->tex0 = H.tex0_ok ? D.tex0 : 0;
    M.st.convs++; M.st.fam_conv[EI[entry].family]++;
    MPR_N3(15, 1);                                          /* task 6.25: every conversion of a batch (all kinds), per tick in the report */
    return 1;
}

static uint32_t entry_bytes(const BEnt *e, uint32_t stride) { return conv_bytes(e->vnum, stride, e->ni, e->nstrips, e->lipdep); }
static int conv_same(const BEnt *e, const Conv *c, uint32_t stride)
{
    return e->vnum == c->vnum && e->ni == c->ni && e->nstrips == c->nstrips && e->tex0_ok == c->tex0_ok && e->tex0 == c->tex0 && e->lipdep == c->lipdep &&
           !memcmp(e->data, c->data, conv_bytes(c->vnum, stride, c->ni, c->nstrips, c->lipdep));
}

/* store the conversion in the entry; the old data stays alive (zombie) until the open unit is flushed if this frame already used the entry */
static int ent_store(BEnt *e, const Conv *c, uint32_t stride)
{
    uint32_t nb = conv_bytes(c->vnum, stride, c->ni, c->nstrips, c->lipdep);
    uint8_t *nd = (uint8_t *)(ALLOC_INJ("vu1hle.ent_store") ? 0 : malloc(nb ? nb : 4));
    if (!nd) {
        ALLOC_FAIL("vu1hle.ent_store", nb);
        return 0;
    }
    memcpy(nd, c->data, nb);
    if (e->data) {
        M.ent_bytes -= e->dbytes;
        if (e->last == V.frame_no && V.ob.open && M.nzomb < MAXUB + 2) M.zomb[M.nzomb++] = e->data; else free(e->data);
    }
    e->data = nd; e->dbytes = nb ? nb : 4;
    M.ent_bytes += e->dbytes;
    if (M.ent_bytes > M.ent_peak) M.ent_peak = M.ent_bytes;
    e->vnum = c->vnum; e->ni = c->ni; e->nstrips = c->nstrips; e->tex0_ok = c->tex0_ok; e->tex0 = c->tex0; e->lipdep = c->lipdep;
    e->id = ++M.idseq & 0x0fffffffu;
    if (!e->id) e->id = ++M.idseq;
    e->stable = 0;
    return 1;
}

static void zomb_free(void)
{
    while (M.nzomb) free(M.zomb[--M.nzomb]);
    M.vol_used = 0;                                      /* every batch of the flushed unit has been emitted: its volatile data is dead */
}

/* ---- meshes */
static inline uint64_t mix64(uint64_t h, uint32_t x) { return (h ^ x) * 0x100000001b3ull; }
static uint64_t unit_key(const Open3D *o)
{
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t i;
    for (i = 0; i < o->nub; i++) {
        const UBatch *u = &o->ub[i];
        h = mix64(h, u->id << 4 | u->bucket);
        if (u->lipdep) { h = mix64(h, u->keep[0]); h = mix64(h, u->keep[1]); h = mix64(h, u->keep[2]); }
    }
    return mix64(h, o->nub);
}

static Mesh *mesh_find(uint64_t key, const Open3D *o)
{
    uint32_t i = M.mhead[(uint32_t)(key ^ key >> 32) & (MESH_HASH - 1)];
    while (i) {
        Mesh *m = &M.mesh[i - 1];
        if (m->key == key && m->nidb == o->nub) {
            uint32_t k;
            for (k = 0; k < o->nub; k++) {
                const UBatch *u = &o->ub[k];
                const uint32_t *w = m->idb + k * 4;
                if (w[0] != (u->id << 4 | u->bucket) || w[1] != u->keep[0] || w[2] != u->keep[1] || w[3] != u->keep[2])
                    break;
            }
            if (k == o->nub)
                return m;
        }
        i = m->nxt;
    }
    return 0;
}

static void mesh_destroy(Mesh *m)
{
    uint32_t h = (uint32_t)(m->key ^ m->key >> 32) & (MESH_HASH - 1), i = M.mhead[h];
    uint16_t *pp = &M.mhead[h];
    while (i) {
        Mesh *c = &M.mesh[i - 1];
        if (c == m) { *pp = c->nxt; break; }
        pp = &c->nxt; i = c->nxt;
    }
    bk_mesh_destroy(m->h);
    M.mesh_bytes -= m->bytes; M.mesh_live--;
    free(m->idb);
    memset(m, 0, sizeof *m);
    m->nxt = (uint16_t)M.mfree; M.mfree = (uint32_t)(m - M.mesh) + 1;
}

/* the least recently drawn mesh that was not drawn this frame, or 0 */
static Mesh *mesh_victim(void)
{
    Mesh *v = 0;
    uint32_t i;
    for (i = 0; i < MESH_MAX; i++) {
        Mesh *m = &M.mesh[i];
        if (m->used && m->last < V.frame_no && (!v || m->last < v->last))
            v = m;
    }
    return v;
}

/* Task 6.86: destroy every persistent mesh (the movie player needs one linear block; the console p14 run had 1647 meshes fall out of the arena into the heap). Between frames only
 * (render thread drained, no open unit): a mesh is only a cache of its unit (key + batch ids), it is created again by the next unit with that key. Returns the meshes destroyed,
 * *bytes the bytes they held. */
uint32_t vu1hle_mesh_purge(uint32_t *bytes)
{
    uint32_t i, n = 0;
    if (!M.inited) { if (bytes) *bytes = 0; return 0; }
    if (bytes) *bytes = M.mesh_bytes;
    for (i = 0; i < MESH_MAX; i++)
        if (M.mesh[i].used) { mesh_destroy(&M.mesh[i]); n++; }
    zomb_free();
    return n;
}

static void mesh_purge_knob(void) { if (M.purge_n && V.frame_no % M.purge_n == 0) vu1hle_mesh_purge(0); }   /* test knob ZERO_MESH_PURGE */

/* vertices at vdst, indices (bucket after bucket, base added) at idst; returns the index count */
static uint32_t unit_emit(const Open3D *o, uint8_t *vdst, uint16_t *idst)
{
    uint32_t stride = bk_vtx3_stride(o->rest.family), off[MAXBUCKET], b, acc = 0, i;
    for (b = 0; b < o->nbuckets; b++) { off[b] = acc; acc += o->bk[b].n; }
    for (i = 0; i < o->nub; i++) {
        const UBatch *u = &o->ub[i];
        const uint16_t *ix = (const uint16_t *)(u->data + (size_t)u->vnum * stride);
        uint16_t *dst = idst + off[u->bucket];
        uint32_t k;
        wcopy(vdst + (size_t)u->base_v * stride, u->data, (size_t)u->vnum * stride);
        if (!u->lipdep) {
            k = 0;
            if (!(((uintptr_t)dst | (uintptr_t)ix) & 3u) && u->base_v + u->vnum <= 65536u) {   /* task 6.9: two indices per word; an index is below vnum, so base_v + index <= 65535 and no carry crosses the halves */
                uint32_t add = (uint32_t)u->base_v * 0x10001u;
                uint32_t *dw = (uint32_t *)dst;
                const uint32_t *iw = (const uint32_t *)ix;
                for (; k + 2 <= u->ni; k += 2)
                    *dw++ = *iw++ + add;
            }
            for (; k < u->ni; k++)
                dst[k] = (uint16_t)(ix[k] + u->base_v);
            off[u->bucket] += u->ni;
        } else {                                               /* receiver flat: the strips whose facing test passed */
            const uint16_t *sc = (const uint16_t *)(u->data + tail_off(u->vnum, stride, u->ni_all));
            uint32_t s, n = 0;
            for (s = 0; s < u->ns; s++) {
                if (u->keep[s >> 5] >> (s & 31) & 1u)
                    for (k = 0; k < sc[s]; k++)
                        dst[n++] = (uint16_t)(ix[k] + u->base_v);
                ix += sc[s];
            }
            off[u->bucket] += n;
        }
    }
    return acc;
}

static void flush_cached(void)
{
    Open3D *o = &V.ob;
    BkFrameBuf *fb = render_fb();
    uint32_t stride = bk_vtx3_stride(o->rest.family), i, b, stable = 1, tris = 0, draws = 0, *cur = render_idx_cursor(), first;
    uint64_t key = unit_key(o);
    Mesh *m = mesh_find(key, o);
    uint16_t *idst;
    int room;

    for (i = 0; i < o->nub; i++)
        stable &= o->ub[i].stable;
    M.st.units++;
    room = in_room_window();
    if (room) M.st.room_units++;
    if (m) {
        m->last = V.frame_no;
        M.st.units_mesh++;
    } else if (stable && o->nub) {
        uint32_t vb = o->nv * stride, need = vb + o->nidx_total * 2u;
        uint8_t *vdst = fb->vtx3 + V.frame_v_off;
        idst = fb->idx + *cur;                                  /* scratch beyond the cursor: the mesh keeps its own copy */
        while (M.mesh_bytes + need > MESH_BYTES_MAX || !M.mfree) {
            Mesh *v = mesh_victim();
            if (!v) break;
            mesh_destroy(v); M.st.mesh_evict++;
        }
        if (M.mesh_bytes + need <= MESH_BYTES_MAX && M.mfree && V.frame_v_off + vb <= fb->vtx3_cap && *cur + o->nidx_total <= fb->idx_cap) {
            BkMesh h;
            uint32_t *idb = 0;
            uint32_t n = unit_emit(o, vdst, idst);
            h = bk_mesh_create(o->rest.family, vdst, o->nv, idst, n);
            if (h && !(idb = (uint32_t *)(ALLOC_INJ("vu1hle.mesh_idb") ? 0 : malloc(o->nub * 16u)))) {   /* no list of batch ids: no mesh, the unit goes through the frame buffer */
                ALLOC_FAIL("vu1hle.mesh_idb", o->nub * 16u); bk_mesh_destroy(h); h = 0;
                M.st.mesh_budget_fail++;
            } else if (h) {
                uint32_t slot = M.mfree - 1, hh = (uint32_t)(key ^ key >> 32) & (MESH_HASH - 1);
                m = &M.mesh[slot];
                M.mfree = m->nxt;
                memset(m, 0, sizeof *m);
                m->key = key; m->h = h; m->nidb = o->nub; m->last = V.frame_no; m->used = 1; m->bytes = need;
                m->idb = idb;
                for (i = 0; i < o->nub; i++) {
                    const UBatch *u = &o->ub[i];
                    m->idb[i * 4] = u->id << 4 | u->bucket; m->idb[i * 4 + 1] = u->keep[0]; m->idb[i * 4 + 2] = u->keep[1]; m->idb[i * 4 + 3] = u->keep[2];
                }
                m->nxt = M.mhead[hh]; M.mhead[hh] = (uint16_t)(slot + 1);
                M.mesh_bytes += need; M.mesh_live++;
                if (M.mesh_bytes > M.mesh_peak) M.mesh_peak = M.mesh_bytes;
                M.st.mesh_create++; M.st.units_mesh++;
                if (room) M.st.b_mesh += 2u * need;
            } else
                M.st.mesh_budget_fail++;
        } else
            M.st.mesh_budget_fail++;
    } else if (!stable)
        M.st.units_unstable++;
    if (m) {
        first = 0;
        for (b = 0; b < o->nbuckets; b++) {
            const Bucket *k = &o->bk[b];
            if (!k->n)
                continue;
            bk_set_state(&k->st);
            if (!draws)
                bk_set_uniforms(open_uni(o), o->nuni);
            bk_draw3d_mesh(m->h, first, k->n);
            first += k->n;
            draws++; tris += k->n / 3;
        }
    } else {
        uint8_t *vdst = fb->vtx3 + V.frame_v_off;
        M.st.units_legacy++;
        idst = fb->idx + *cur;
        unit_emit(o, vdst, idst);
        if (room) M.st.b_emit += o->nv * stride + o->nidx_total * 2u;
        o->v_off = V.frame_v_off;
        V.frame_v_off += o->nv * stride;
        for (b = 0; b < o->nbuckets; b++) {
            const Bucket *k = &o->bk[b];
            if (!k->n)
                continue;
            first = *cur;
            *cur += k->n;
            bk_set_state(&k->st);
            if (!draws)
                bk_set_uniforms(open_uni(o), o->nuni);
            bk_draw3d(first, k->n, o->v_off, o->nv);
            draws++; tris += k->n / 3;
        }
    }
    if (room) { M.st.room_draws += draws; if (m) M.st.room_units_mesh++; }
    V.st.draws += draws;
    V.f_draws += draws;
    if (draws)
        render_3d_issued(draws, tris);
    zomb_free();
}

static void mesh_summary(void)
{
    uint32_t f;
    if (!M.inited || !M.mode)
        return;
    plat_log("vu1hle: mesh mode %d batches=%u hit=%u miss(new=%u changed=%u) convs=%u shadow=%u stale=%u rot_checks=%u rot_bad=%u nocache=%u ent_evict=%u\n",
             M.mode, (unsigned)M.st.batches, (unsigned)M.st.hit, (unsigned)M.st.miss_new, (unsigned)M.st.miss_sample,
             (unsigned)M.st.convs, (unsigned)M.st.shadow, (unsigned)M.st.stale, (unsigned)M.st.rot_checks, (unsigned)M.st.rot_bad, (unsigned)M.st.nocache, (unsigned)M.st.ent_evict);
    if (M.st.room_frames)
        plat_log("vu1hle: mesh room frames (ticks 1300..9999) %u, per drawn frame: batches %.1f conversions %.1f units %.1f (from a mesh %.1f) draws %.1f; bytes: hashed %.0f sampled %.0f converted in %.0f out %.0f emitted to the frame buffer %.0f written for meshes %.0f\n",
                 (unsigned)M.st.room_frames, (double)M.st.room_batches / M.st.room_frames, (double)M.st.room_conv / M.st.room_frames, (double)M.st.room_units / M.st.room_frames,
                 (double)M.st.room_units_mesh / M.st.room_frames, (double)M.st.room_draws / M.st.room_frames, (double)M.st.b_hash / M.st.room_frames, (double)M.st.b_samp / M.st.room_frames,
                 (double)M.st.b_conv_in / M.st.room_frames, (double)M.st.b_conv_out / M.st.room_frames, (double)M.st.b_emit / M.st.room_frames, (double)M.st.b_mesh / M.st.room_frames);
    plat_log("vu1hle: mesh static state %u bytes (cache tables), HLE state %u bytes\n", (unsigned)sizeof M, (unsigned)sizeof V);
    plat_log("vu1hle: volatile batches n=%u m=%u: drawn volatile=%u arena_full=%u\n", (unsigned)M.vol_n, (unsigned)M.vol_m, (unsigned)M.st.vol, (unsigned)M.st.vol_over);
    plat_log("vu1hle: mesh descriptors per batch %.1f\n", M.st.batches ? (double)M.st.descs / M.st.batches : 0.0);
    for (f = 1; f < 5; f++)
        plat_log("vu1hle: mesh family %u: batches=%u hit=%u conv=%u volatile=%u room-window bytes: hashed %llu converted %llu volatile-converted %llu\n", (unsigned)f, (unsigned)M.st.fam_batch[f], (unsigned)M.st.fam_hit[f], (unsigned)M.st.fam_conv[f],
                 (unsigned)M.st.fam_vol[f], (unsigned long long)M.st.fam_hash_b[f], (unsigned long long)M.st.fam_conv_b[f], (unsigned long long)M.st.fam_vol_b[f]);
    plat_log("vu1hle: mesh units=%u mesh=%u legacy=%u unstable=%u created=%u evicted=%u budget_fail=%u live=%u entries=%u entry_bytes peak=%u mesh_bytes peak=%u\n",
             (unsigned)M.st.units, (unsigned)M.st.units_mesh, (unsigned)M.st.units_legacy, (unsigned)M.st.units_unstable, (unsigned)M.st.mesh_create, (unsigned)M.st.mesh_evict,
             (unsigned)M.st.mesh_budget_fail, (unsigned)M.mesh_live, (unsigned)M.ent_live, (unsigned)M.ent_peak, (unsigned)M.mesh_peak);
}

/* One drawn MSCAL with the cache on. Same effects as the uncached path (state injection, batching, statistics), but the batch is converted only when
 * the cache cannot vouch for it, and its vertices and indices are put together at flush time (flush_cached). */
static void cached_emit(BEnt *e, uint32_t entry, int vol);
static void mscal_cached(const GfxMscal *m, uint32_t entry)
{
    const EntryInfo *ei = &EI[entry];
    Open3D *o = &V.ob;
    uint32_t stride = bk_vtx3_stride(ei->family), samp = 0, cls, bucket, base_v, nuni, ok, pend_v, pend_i, content = ei->family == BK_FAM_LIT || ei->family == BK_FAM_CASTER;
    uint64_t akey, prim, fh = 0;
    BEnt *e;
    UBatch *ub;
    RenderView rv;
    BkState st;
    BkFrameBuf *fb = render_fb();
    uint8_t *uni;
    int full, have_cv = 0, vsame, room, vol = 0, cvfail;
    uint32_t tot_in = 0;
    uint64_t vid = 0;
    VTrk *vt = 0;
    BEnt vtmp;

    M.st.batches++; M.st.fam_batch[ei->family]++; M.st.descs += m->nunp;
    mp_rhit = 0; mp_rsamp = mp_on && !(mp_rcnt++ & mp_rmask);
    room = in_room_window();
    if (room) {
        uint32_t k;
        M.st.room_batches++;
        for (k = 0; k < m->nunp; k++) tot_in += m->unp[k].nbytes;
        if (M.st.last_room_frame != V.frame_no) { M.st.last_room_frame = V.frame_no; M.st.room_frames++; }
    }
    if (content && M.vol_n) {
        /* task 6.10: a batch whose words changed in each of the last vol_n hashed frames is volatile: no key, no hash, no cache entry; it is converted from the current
         * words into the open unit's arena, exactly the conversion of a miss, and used for this unit only (id 0, not stable, so no mesh is ever made of it or found for it).
         * Every vol_m frames the normal path runs once (it hashes) and decides again. */
        vid = vol_id_of(m, entry);
        vt = &M.vt[(uint32_t)(vid ^ vid >> 32) & (VT_N - 1)];
        if (vt->id == vid && vt->chg >= M.vol_n && V.frame_no - vt->probe < M.vol_m) {
            if (!convert(m, entry, &M.cv))
                return;                                    /* same as a failed conversion on the miss path: the batch is dropped */
            if (M.vol_used + ((conv_bytes(M.cv.vnum, stride, M.cv.ni, M.cv.nstrips, M.cv.lipdep) + 15u) & ~15u) <= VOL_ARENA) {
                memset(&vtmp, 0, sizeof vtmp);
                vtmp.vnum = M.cv.vnum; vtmp.ni = M.cv.ni; vtmp.nstrips = M.cv.nstrips; vtmp.tex0_ok = M.cv.tex0_ok; vtmp.tex0 = M.cv.tex0; vtmp.lipdep = M.cv.lipdep;
                e = &vtmp; vol = 1;
                M.st.vol++; M.st.fam_vol[ei->family]++; M.st.fam_vol_b[ei->family] += tot_in;
                if (room) { M.st.b_conv_in += tot_in; M.st.room_conv++; }
                goto have_entry;
            }
            M.st.vol_over++;                               /* arena full: the normal path (converts again, rare) */
        }
    }
    MPR_IN();
    MPR_N2(0, 1);
    if (content) {
        uint64_t lk = akey_of(m, entry, 0);
        fh = vu1hle_fullhash(m);
        if (mp_on) { uint32_t k2; uint64_t b2 = 0; for (k2 = 0; k2 < m->nunp; k2++) b2 += m->unp[k2].nbytes; MPR_N2(2, b2); }
        akey = lk ^ (fh + 0x9e3779b97f4a7c15ull + (lk << 6) + (lk >> 2));
        if (room) M.st.b_hash += tot_in;
        if (vt) {
            if (vt->id != vid) { vt->id = vid; vt->chg = 0; }
            else if (vt->fh == akey) vt->chg = 0;
            else if (vt->chg < 255) vt->chg++;
            vt->fh = akey; vt->probe = V.frame_no;
        }
        if (room) M.st.fam_hash_b[ei->family] += tot_in;
    } else {
        akey = akey_of(m, entry, 1);
        samp = sample_of(m);
        MPR_N2(2, m->nunp * 8u);
        if (room) M.st.b_samp += m->nunp * 8u;
    }
    e = ent_find(akey);
    if (!e)
        vsame = 0;
    else if (content)
        vsame = 1;                                         /* the key is the content */
    else if (e->hits < M.young) { fh = vu1hle_fullhash(m); if (mp_on) { uint32_t k2; uint64_t b2 = 0; for (k2 = 0; k2 < m->nunp; k2++) b2 += m->unp[k2].nbytes; MPR_N2(2, b2); } vsame = e->fh == fh; if (room) { M.st.b_hash += tot_in; M.st.fam_hash_b[ei->family] += tot_in; } }
    else vsame = e->samp == samp;
    ok = vsame;
    if (e && !ok) M.st.miss_sample++;
    MPR_OUT(MPST_HASH);
    full = e && (M.mode == 2 || M.mode == 3 || ((uint32_t)(e - M.ent) + V.frame_no) % M.rot == 0);
    MPR_IN();
    if (full) {                                            /* rotating full compare / full compare mode / shadow check */
        int shadow = M.mode == 3, rot = M.mode == 1;
        if (!convert(m, entry, &M.cv)) {
            ent_free(e); e = 0; ok = 0;
        } else {
            have_cv = 1;
            M.st.rot_checks += rot; M.st.shadow += shadow;
            if (conv_same(e, &M.cv, stride)) {
                ok = 1;
            } else {
                if (ok) {
                    M.st.stale++; M.st.rot_bad += rot;
                    if (getenv("ZERO_MESH_DEBUG") && M.st.stale < 40)
                        plat_log("\nstale %s hits %u nunp=%u vnum %u/%u ni %u/%u\n", ei->name, (unsigned)e->hits, (unsigned)m->nunp, e->vnum, M.cv.vnum, e->ni, M.cv.ni);
                }
                if (!(shadow && ok))                       /* shadow check: report only, keep serving the cached data */
                    ok = 0;
            }
        }
    }
    MPR_OUT(MPST_CONV);
    if (!ok) {
        int fresh = !e;
        if (fresh) {
            e = ent_alloc(akey);
            if (!e) { M.st.nocache++; once(0x9100u, "mesh cache: no entry slot", ENT_MAX, 0); return; }
            M.st.miss_new++;
        }
        MPR_IN();
        cvfail = (!have_cv && !convert(m, entry, &M.cv)) || !ent_store(e, &M.cv, stride);
        MPR_OUT(MPST_CONV);
        if (cvfail) {
            if (fresh || !e->data) ent_free(e);
            return;
        }
        if (room) { M.st.fam_conv_b[ei->family] += tot_in; M.st.b_conv_in += tot_in; M.st.b_conv_out += 2u * conv_bytes(M.cv.vnum, stride, M.cv.ni, M.cv.nstrips, M.cv.lipdep); M.st.room_conv++; }
        e->samp = samp; e->entry = (uint8_t)entry;
        if (!fh) fh = vu1hle_fullhash(m);   /* young again: every word is hashed until it has survived M.young hits */
        e->fh = fh; e->hits = 0;
    } else {
        M.st.hit++; M.st.fam_hit[ei->family]++; mp_rhit = 1;
        if (e->hits < 255) e->hits++;
        if (e->last < V.frame_no && (content || e->hits >= M.young)) e->stable = 1;
    }
have_entry:
    if (V.nat_arm && !V.nat_last && !vol && e->data)         /* task 6.23: a native draw record missed and was parsed: the entry this batch used is what the record's identity stands for */
        V.nat_last = (uint64_t)(uint32_t)(e - M.ent) | (uint64_t)e->id << 12 | (uint64_t)V.prog << 40 | 1ull << 63;
    cached_emit(e, entry, vol);
}

/* The part of a drawn batch that follows the entry (found, validated or just converted): state, uniform block, join the open unit. Shared by mscal_cached and the native hit path (vu1hle_native_draw). */
static void cached_emit(BEnt *e, uint32_t entry, int vol)
{
    const EntryInfo *ei = &EI[entry];
    Open3D *o = &V.ob;
    uint32_t stride = bk_vtx3_stride(ei->family), cls, bucket, base_v, nuni, pend_v, pend_i;
    uint64_t prim;
    UBatch *ub;
    RenderView rv;
    BkState st;
    BkFrameBuf *fb = render_fb();
    uint8_t *uni;
    e->last = V.frame_no;

    pend_v = o->open ? o->nv * bk_vtx3_stride(o->rest.family) : 0; pend_i = o->open ? o->nidx_total : 0;
    if (V.frame_v_off + pend_v + e->vnum * stride > fb->vtx3_cap || *render_idx_cursor() + pend_i + e->vnum * 3 > fb->idx_cap) {
        V.st.overflow++;
        once(0x9000u, "3D frame buffer full, batches dropped", fb->vtx3_cap, fb->idx_cap);
        return;
    }
    cls = ei->family == BK_FAM_CASTER ? 6u : ei->family == BK_FAM_RECEIVER ? 7u : (uint32_t)ei->no_lw * 2u + (ei->sense < 0 ? 1u : 0u);
    prim = (uint64_t)(V.P[ei->textured ? 4 : 3][1] >> 15) & 0x7ffu;
    MPR_IN();
    memset(&rv, 0, sizeof rv); rv.kx = rv.ky = 1.0f; rv.kz = 1.0f / 16777216.0f;
    if (e->tex0_ok && ei->family != BK_FAM_RECEIVER)
        render_inject_reg(0x06, e->tex0);
    render_inject_reg(0x00, prim);
    if (!render_3d_state(&st, &rv))
        return;
    st.family = (uint8_t)ei->family;
    st.cull = (uint8_t)cull_of(entry);
    SP_V(SPR_BAT, nuni = build_uniforms(cls, &rv, &uni));
    MPR_OUT(MPST_UNI);
    MPR_IN();
    SP_V(SPR_BAT, batch_join(cls, nuni, &st, e->vnum, 1, &bucket, &base_v));
    MPR_OUT(MPST_JOIN);
    if (vol) {                                             /* after the join: it may have flushed the previous unit and emptied the arena */
        uint32_t nb = conv_bytes(M.cv.vnum, stride, M.cv.ni, M.cv.nstrips, M.cv.lipdep);
        e->data = M.vol_arena + M.vol_used;
        memcpy(e->data, M.cv.data, nb);
        M.vol_used += (nb + 15u) & ~15u;
    }
    ub = &o->ub[o->nub++];
    ub->data = e->data; ub->id = e->id; ub->base_v = base_v; ub->vnum = e->vnum; ub->ni = ub->ni_all = e->ni; ub->bucket = (uint8_t)bucket; ub->stable = e->stable;
    ub->lipdep = e->lipdep; ub->ns = e->nstrips; ub->keep[0] = ub->keep[1] = ub->keep[2] = 0;
    if (e->lipdep) {                                       /* the receiver facing test with the current LIP, per strip (exactly build_tris' rule) */
        const uint16_t *sc = (const uint16_t *)(e->data + tail_off(e->vnum, stride, e->ni));
        const float *nrm = (const float *)(e->data + tail_off(e->vnum, stride, e->ni) + ((e->nstrips * 2u + 3u) & ~3u));
        uint32_t s, n = 0;
        for (s = 0; s < e->nstrips; s++)
            if (lip_dot(nrm[s * 3], nrm[s * 3 + 1], nrm[s * 3 + 2]) < 0.0f) { ub->keep[s >> 5] |= 1u << (s & 31); n += sc[s]; }
        ub->ni = (uint16_t)n;
    }
    o->bk[bucket].n += ub->ni; o->nidx_total += ub->ni; o->nv += e->vnum;
    V.st.drawn[entry]++;
    MPR_N2(12 + ei->family, 1);
    V.st.verts += e->vnum; V.st.strips += e->nstrips; V.f_strips += e->nstrips;
    V.f_verts += e->vnum; V.f_tris += ub->ni / 3; V.st.tris += ub->ni / 3; V.f_vbytes += e->vnum * stride; V.f_ibytes += ub->ni * 2u;
    V.frame_active = 1;
    mp_rbat = 1;
}



/* ---------------------------------------------------------------- task 6.25 (native=3): skin records (docs/phase6/6.25-skinned-shared.md)
 * A skinned or morphed mesh's vertex packet is produced by the game once per generation (a counter of the game) into the HAL's skin arena; its record names the mesh and the generation. The entry of the batch is
 * keyed by (generation, mesh), not by a hash of the vertex words: the first batch of a generation converts (from descriptors the HAL made from a remembered template, or from the parser the first time), every later
 * batch of the same generation (the mirror pass, a second draw) is drawn from the same entry (cached_emit). Entries are not stable (never become part of a persistent mesh: their data changes with every generation) and are
 * freed at the next frame begin. A generation claim is checked only in verify mode (sk_arm 2: the batch is converted again and compared with the entry). */
#define SKE_MAX 512u
static uint16_t sk_slot[SKE_MAX];                   /* entry slots (index into M.ent) of the live skin entries */
static uint32_t sk_n;
static struct { uint32_t hits, convs, verified, refuted, swept, nocache, full, convb, cross; } SK;
static unsigned sk_row(void) { return mp_rcur ? ((mp_rcur & 0x80u ? 1u : 0u) + (((mp_rcur >> 4) & 7u) == MPF_STATIC ? 2u : 0u)) : 0u; }       /* the statistics row of the record being executed (HAL: gfx_stream.c n2_skin) */
static uint64_t sk_akey(uint64_t key) { return (((key ^ 0x5bd1e9955bd1e995ull) * 0x9e3779b97f4a7c15ull) | 1ull << 63); }
static void sk_forget(BEnt *e)                       /* the entry is being freed: out of the list */
{
    uint32_t i, slot = (uint32_t)(e - M.ent);
    for (i = 0; i < sk_n; i++)
        if (sk_slot[i] == slot) { sk_slot[i] = sk_slot[--sk_n]; return; }
}
static uint32_t sk_keep(void)                       /* frames an entry is kept after its last use: 1; the negative test of run_native.sh (ZERO_NATIVE_NEG=3, stale generations) keeps them 3 so that a stale claim meets its entry */
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("ZERO_NATIVE_NEG"); v = e && atoi(e) == 3 ? 3 : 1; }
    return (uint32_t)v;
}
static void sk_sweep(void)
{
    uint32_t i = 0;
    while (i < sk_n) {
        BEnt *e = &M.ent[sk_slot[i]];
        if (!e->id || !e->skin || e->last + (e->hits ? 2u : 1u) * (sk_keep() == 3 ? 3u : 1u) <= V.frame_no) {
            if (e->id && e->skin) { ent_free(e); SK.swept++; }
            sk_slot[i] = sk_slot[--sk_n];
        } else
            i++;
    }
}
uint32_t vu1hle_skin_stat(uint32_t i)
{
    switch (i) {
    case 0: return SK.hits;
    case 1: return SK.convs;
    case 2: return SK.verified;
    case 3: return SK.refuted;
    case 4: return SK.swept;
    case 5: return SK.nocache;
    case 6: return sk_n;
    case 7: return SK.convb;
    case 8: return SK.cross;
    case 9: return M.ent_peak;
    default: return 0;
    }
}
void vu1hle_skin_arm(uint64_t key, uint32_t gen, int mode)
{
    V.sk_arm = mode; V.sk_key = key; V.sk_gen = gen;
}
/* the draw of an entry that is already there: 1 = done (or bookkeeping only when the tick is not drawn: then the entry need not exist), 0 = the HAL must supply the batch */
int vu1hle_skin_draw(uint64_t key, uint32_t gen, int drawing, uint32_t ncodes)
{
    uint32_t entry;
    BEnt *e;
    const EntryInfo *ei;
    if (!V.init)
        init_once();
    if (!M.inited)
        mesh_init();
    if (!M.mode || V.oracle)
        return 0;
    e = ent_find(sk_akey(key));
    if (!e || !e->skin || e->sgen != gen || !e->data)
        return 0;
    if (V.up_n) {
        V.prog = V.up_n == 852 ? VU1P_SG : V.up_n == 1197 ? VU1P_P0 : V.up_n == 1626 ? VU1P_P2 : V.up_n == 1231 ? VU1P_S : VU1P_NONE;
        if (!V.prog)
            once(0x6000u + V.up_n, "unknown microprogram image (instruction count)", V.up_n, 0);
        V.up_n = 0;
    }
    if (V.prog != e->prog)
        return 0;
    entry = e->entry; ei = &EI[entry];
    if (drawing && !render_fb()->vtx3)
        return 0;
    V.st.mscal[entry]++; V.f_ent[entry]++; V.f_mscal++;
    V.st.mscnt += ncodes > 1 ? ncodes - 1 : 0;
    if (!drawing)
        return 1;
    M.st.batches++; M.st.fam_batch[ei->family]++; M.st.hit++; M.st.fam_hit[ei->family]++; mp_rhit = 1; mp_rsamp = 0;
    SK.hits++; SK.cross += e->last != V.frame_no; MPR_N3(sk_row(), 1);
    {
        uint32_t d0 = V.st.drawn[entry], v0 = V.st.verts;
        cached_emit(e, entry, 0);
        if (V.st.drawn[entry] != d0) { V.st.nat_batches++; V.st.nat_verts += V.st.verts - v0; V.st.nat2_fam[ei->family]++; V.st.nat2_hit++; MPR_N2(1, 1); MPR_N2(17 + ei->family, 1); }
    }
    return 1;
}
/* the batch of an armed skin record (called by vu1hle_mscal for the first MSCAL, drawing, mesh cache on): the entry of (key, generation), converted if it is not there */
static void skin_mscal(const GfxMscal *m, uint32_t entry)
{
    const EntryInfo *ei = &EI[entry];
    uint32_t stride = bk_vtx3_stride(ei->family);
    uint64_t ak = sk_akey(V.sk_key);
    BEnt *e = ent_find(ak);
    int fresh = 0, have = e && e->skin && e->sgen == V.sk_gen && e->data, verify = (V.sk_arm & 15) == 2, v0 = 0, morph = V.sk_arm >> 4;
    uint32_t d0 = V.st.drawn[entry], vv0 = V.st.verts;
    V.sk_arm = 0;
    M.st.batches++; M.st.fam_batch[ei->family]++; M.st.descs += m->nunp;
    mp_rhit = 0; mp_rsamp = mp_on && !(mp_rcnt++ & mp_rmask);
    (void)v0;
    if (have && !verify) {                                 /* the entry of this generation is there (a second batch of the same vertices): no conversion */
        M.st.hit++; M.st.fam_hit[ei->family]++; mp_rhit = 1; SK.hits++; SK.cross += e->last != V.frame_no; MPR_N3(sk_row(), 1);
        goto emit;
    }
    MPR_IN();
    if (verify && have) {                                  /* verify: the same words must convert to the same data */
        int ok = convert(m, entry, &M.cv) && conv_same(e, &M.cv, stride);
        SK.verified++;
        if (!ok) SK.refuted++;
        if (ok) {
            M.st.hit++; M.st.fam_hit[ei->family]++; mp_rhit = 1; SK.hits++; MPR_N3(sk_row(), 1);
            MPR_OUT(MPST_CONV);
            goto emit;
        }
        if (!ent_store(e, &M.cv, stride)) { MPR_OUT(MPST_CONV); return; }          /* the claim was wrong: serve the right data */
        e->entry = (uint8_t)entry; e->prog = (uint8_t)V.prog; e->sgen = V.sk_gen;
        MPR_OUT(MPST_CONV);
        goto emit;
    }
    if (!e) {
        if (sk_n >= SKE_MAX) { sk_sweep(); }
        if (sk_n >= SKE_MAX) { SK.full++; MPR_OUT(MPST_CONV); return; }
        e = ent_alloc(ak);
        if (!e) { M.st.nocache++; SK.nocache++; MPR_OUT(MPST_CONV); return; }
        e->skin = 1; sk_slot[sk_n++] = (uint16_t)(e - M.ent);
        fresh = 1; M.st.miss_new++;
    }
    if (!convert(m, entry, &M.cv) || !ent_store(e, &M.cv, stride)) {
        if (fresh || !e->data) { sk_forget(e); ent_free(e); }
        MPR_OUT(MPST_CONV);
        return;
    }
    MPR_OUT(MPST_CONV);
    e->entry = (uint8_t)entry; e->prog = (uint8_t)V.prog; e->sgen = V.sk_gen; e->stable = 0; e->hits = (uint8_t)morph; e->samp = 0; e->fh = 0;       /* hits: 1 = a morph mesh, kept two frames */
    SK.convs++; SK.convb += conv_bytes(M.cv.vnum, stride, M.cv.ni, M.cv.nstrips, M.cv.lipdep);
    MPR_N3(4 + sk_row(), 1); MPR_N3(8 + sk_row(), conv_bytes(M.cv.vnum, stride, M.cv.ni, M.cv.nstrips, M.cv.lipdep));
emit:
    cached_emit(e, entry, 0);
    if (V.st.drawn[entry] != d0) { V.st.nat_batches++; V.st.nat_verts += V.st.verts - vv0; }
}
/* ---------------------------------------------------------------- task 6.23: native batch records (docs/phase6/6.23-native-static-batches.md)
 * The game hands over, instead of the 47 qword header packet and the 8..24 qword material packets, the qwords of VU memory the programs read (the HAL calls these); they go into the same
 * persistent image P the UNPACKs write, so the uniform blocks are built by the same code from the same image. A draw record is looked up by its handle (entry slot, id, program): a valid one
 * is drawn from the cached conversion, without the VIF parser, the UNPACK descriptors, the hash of the vertex data or the VU1 interpretation (cached_emit is what the batch path runs after it
 * has found or converted its entry). Anything the handle cannot vouch for returns 0 and the HAL parses the record's packets the old way (a miss), which also makes the next handle. */
static void put_qwords(uint32_t q0, uint32_t n, const uint32_t *w, int *changed)
{
    uint32_t i, k;
    for (i = 0; i < n; i++)
        for (k = 0; k < 4; k++)
            if (V.P[q0 + i][k] != w[i * 4 + k]) { V.P[q0 + i][k] = w[i * 4 + k]; *changed = 1; }
}
void vu1hle_native_hdr(const uint32_t *rec)
{
    uint32_t q, mlo = rec[1], mhi = rec[2], p3 = (rec[3] & 0x7ffu) << 15, p4 = ((rec[3] >> 16) & 0x7ffu) << 15;      /* only bits 15..25 of the two GIF templates' PRIM words are ever read */
    const uint32_t *w = rec + 4;
    int changed = 0;
    if (!V.init)
        init_once();
    if ((V.P[3][1] & (0x7ffu << 15)) != p3) { V.P[3][1] = (V.P[3][1] & ~(0x7ffu << 15)) | p3; changed = 1; }
    if ((V.P[4][1] & (0x7ffu << 15)) != p4) { V.P[4][1] = (V.P[4][1] & ~(0x7ffu << 15)) | p4; changed = 1; }
    for (q = 0; q < 32; q++)
        if (mlo >> q & 1) { put_qwords(q, 1, w, &changed); w += 4; }
    for (q = 0; q < 14; q++)
        if (mhi >> q & 1) { put_qwords(32 + q, 1, w, &changed); w += 4; }
    if (changed || !render_drawing()) { V.gen++; if (changed) V.st.persist_gen++; }
}
void vu1hle_native_mat(const uint32_t *rec)
{
    uint32_t flags = rec[1];
    const uint32_t *w = rec + 4;
    int changed = 0;
    if (!V.init)
        init_once();
    put_qwords(46, 7, w, &changed); w += 28;
    if (flags & 1u) { put_qwords(53, 7, w, &changed); w += 28; }
    if (flags & 2u) { put_qwords(60, 7, w, &changed); }
    if (changed || !render_drawing()) { V.gen++; if (changed) V.st.persist_gen++; }
}
int vu1hle_native_valid(uint64_t h)
{
    BEnt *e;
    if (!(h >> 63) || (uint32_t)(h & 0xfffu) >= ENT_MAX)
        return 0;
    e = &M.ent[h & 0xfffu];
    return e->id == (uint32_t)((h >> 12) & 0x0fffffffu) && e->data != 0;
}
void vu1hle_native_arm(void) { V.nat_arm = 1; V.nat_last = 0; }
uint64_t vu1hle_native_last(void) { uint64_t h = V.nat_last; V.nat_arm = 0; V.nat_last = 0; return h; }
int vu1hle_native_draw(uint64_t h, int drawing, uint32_t ncodes)
{
    uint32_t slot, id, prog, entry;
    BEnt *e;
    const EntryInfo *ei;
    if (!V.init)
        init_once();
    if (!M.inited)
        mesh_init();
    if (!(h >> 63) || !M.mode || V.oracle)
        return 0;
    slot = (uint32_t)(h & 0xfffu); id = (uint32_t)(h >> 12) & 0x0fffffffu; prog = (uint32_t)(h >> 40) & 7u;
    e = &M.ent[slot];
    if (e->id != id || !e->data)
        return 0;
    if (V.up_n) {                                           /* a microprogram upload came with the chain: identify it (as vu1hle_mscal does) */
        V.prog = V.up_n == 852 ? VU1P_SG : V.up_n == 1197 ? VU1P_P0 : V.up_n == 1626 ? VU1P_P2 : V.up_n == 1231 ? VU1P_S : VU1P_NONE;
        if (!V.prog)
            once(0x6000u + V.up_n, "unknown microprogram image (instruction count)", V.up_n, 0);
        V.up_n = 0;
    }
    if (V.prog != prog)
        return 0;
    entry = e->entry; ei = &EI[entry];
    if (drawing && !render_fb()->vtx3)
        return 0;
    V.st.mscal[entry]++; V.f_ent[entry]++; V.f_mscal++;
    V.st.mscnt += ncodes > 1 ? ncodes - 1 : 0;
    if (!drawing)
        return 1;
    M.st.batches++; M.st.fam_batch[ei->family]++; M.st.hit++; M.st.fam_hit[ei->family]++; mp_rhit = 1; mp_rsamp = 0;
    if (e->hits < 255) e->hits++;
    if (e->last < V.frame_no && ((ei->family == BK_FAM_LIT || ei->family == BK_FAM_CASTER) || e->hits >= M.young)) e->stable = 1;
    {
        uint32_t d0 = V.st.drawn[entry], v0 = V.st.verts;
        cached_emit(e, entry, 0);
        if (V.st.drawn[entry] != d0) { V.st.nat_batches++; V.st.nat_verts += V.st.verts - v0; V.st.nat2_fam[ei->family]++; V.st.nat2_hit++; MPR_N2(1, 1); MPR_N2(17 + ei->family, 1); }
    }
    return 1;
}

uint32_t vu1hle_mesh_stat(uint32_t i)
{
    switch (i) {
    case 0: return M.st.batches;
    case 1: return M.st.hit;
    case 2: return M.st.convs;
    case 3: return M.st.units_mesh;
    case 4: return M.st.units_legacy;
    case 5: return M.st.stale;
    case 6: return M.st.mesh_create;
    case 7: return M.ent_peak;
    case 8: return M.mesh_peak;
    default: return 0;
    }
}

void vu1hle_vol_config(uint32_t n, uint32_t m)             /* task 6.10: 0 = volatile batches off */
{
    if (!M.inited)
        mesh_init();
    M.vol_n = n > 255 ? 255 : n; M.vol_m = m ? m : 1;
}

void vu1hle_mesh_config(int mode, uint32_t young, uint32_t rot)
{
    if (!M.inited)
        mesh_init();
    M.mode = mode & 3; M.young = young > 255 ? 255 : young; M.rot = rot ? rot : 1;
}

static void mesh_reset(void)                                /* tests: forget every entry and destroy every mesh (the mode setting stays) */
{
    uint32_t i, mode = M.mode, rot = M.rot, young = M.young, stats = (uint32_t)M.stats, vn = M.vol_n, vm = M.vol_m;
    int inited = M.inited;
    for (i = 0; i < MESH_MAX; i++)
        if (M.mesh[i].used) mesh_destroy(&M.mesh[i]);
    for (i = 0; i < ENT_MAX; i++)
        free(M.ent[i].data);
    zomb_free();
    memset(&M, 0, sizeof M);
    if (inited) { mesh_init(); M.mode = (int)mode; M.rot = rot; M.young = young; M.stats = (int)stats; M.vol_n = vn; M.vol_m = vm; }
}

#ifdef VU1_IDENT
#include "vu1hle_ident.inc"
#endif

void vu1hle_mscal(const GfxMscal *m, int drawing)
{
    uint32_t entry, prog;
    const EntryInfo *ei;
    uint32_t nuni;
    uint8_t *uni;
    uint8_t *vb;
    uint16_t *ib = 0;
    RenderView rv;
    BkState st;
    Open3D *o = &V.ob;
#ifdef VU1_IDENT
    uint64_t rb0 = 0;
#endif

    if (!V.init)
        init_once();
    if (m->cmd == 0x17) { V.st.mscnt++; return; }          /* continuation of the draw that was started by MSCAL */
    if (m->unp_lost) { V.st.unp_lost += m->unp_lost; once(0x5000u, "HAL dropped UNPACK descriptors (list or arena full)", m->unp_lost, 0); }
    if (V.up_n) {                                           /* new microprogram image: identify by instruction count */
        V.prog = V.up_n == 852 ? VU1P_SG : V.up_n == 1197 ? VU1P_P0 : V.up_n == 1626 ? VU1P_P2 : V.up_n == 1231 ? VU1P_S : VU1P_NONE;
        if (!V.prog)
            once(0x6000u + V.up_n, "unknown microprogram image (instruction count)", V.up_n, 0);
        V.up_n = 0;
    }
    prog = V.prog;
    entry = entry_of(prog, m->addr);
    V.st.mscal[entry]++;
    V.f_ent[entry]++;
    V.f_mscal++;
    if (!entry) {
        V.st.unknown++;
        once(0x7000u + prog * 0x10000u + m->addr, "UNKNOWN program/entry point, batch skipped", prog, m->addr);
        return;
    }
    ei = &EI[entry];
    if (ei->dead) {
        V.st.dead_entry++;
        once(0x8000u + entry, "entry point that the shipped data never uses was started, batch skipped", entry, m->addr);
        return;
    }
    if (!drawing && !(V.oracle && V.force))
        return;
    if (drawing && !V.oracle && render_fb()->vtx3) {
        if (!M.inited)
            mesh_init();
        if (M.mode) {
            uint32_t v0 = V.st.verts, d0 = V.st.drawn[entry];
            if (V.sk_arm) { skin_mscal(m, entry); return; }
            mscal_cached(m, entry);
            if (gfx_native_now && V.st.drawn[entry] != d0) { V.st.nat_batches++; V.st.nat_verts += V.st.verts - v0; if (gfx_native_now == 2) { V.st.nat2_fam[ei->family]++; MPR_N2(17 + ei->family, 1); } }
            return;
        }
    }

#ifdef VU1_PROFILE
    V.pt = __builtin_ia32_rdtsc();
#endif
    build_regions(m);
#ifdef VU1_IDENT
    rb0 = id_rb;
#endif
    PTS(0);
    {
        uint32_t stride = bk_vtx3_stride(ei->family), cls, base_v = 0, t, ni = 0, bucket = 0;
        uint64_t prim;
        BkFrameBuf *fb = render_fb();
        int direct = drawing && fb->vtx3 != 0;

        if (!parse_hdr(entry))
            return;
        PTS(1);
        if (direct && (V.frame_v_off + H.vnum * stride > fb->vtx3_cap || *render_idx_cursor() + H.vnum * 3 > fb->idx_cap)) {
            V.st.overflow++;
            once(0x9000u, "3D frame buffer full, batches dropped", fb->vtx3_cap, fb->idx_cap);
            return;
        }
        cls = ei->family == BK_FAM_CASTER ? 6u : ei->family == BK_FAM_RECEIVER ? 7u : (uint32_t)ei->no_lw * 2u + (ei->sense < 0 ? 1u : 0u);
        prim = (uint64_t)(V.P[ei->textured ? 4 : 3][1] >> 15) & 0x7ffu;
        memset(&rv, 0, sizeof rv); rv.kx = rv.ky = 1.0f; rv.kz = 1.0f / 16777216.0f;
        if (direct) {
            if (H.tex0_ok && ei->family != BK_FAM_RECEIVER)     /* task 3.3: the receiver microcode (sgsuvs DPS) does not kick the A+D packet: PCSX2 draws receivers with the shadow map TEX0 the game set, not the room material in the batch */
                render_inject_reg(0x06, D.tex0);
            render_inject_reg(0x00, prim);
            if (!render_3d_state(&st, &rv))
                return;
            st.family = (uint8_t)ei->family;
            st.cull = (uint8_t)cull_of(entry);
        }
        PTS(2);
        SP_V(SPR_BAT, nuni = build_uniforms(cls, &rv, &uni));
        PTS(3);
        if (direct) {
            SP_V(SPR_BAT, batch_join(cls, nuni, &st, H.vnum, 0, &bucket, &base_v));
            vb = fb->vtx3 + o->v_off + (size_t)o->nv * stride;
            ib = bucket_idx[bucket] + o->bk[bucket].n;
        } else
            vb = V.sv;
        PTS(4);
        if (!decode_body(entry, vb))
            return;
        PTS(5);
        build_tris(entry, vb, 0);
#ifdef VU1_IDENT
        if (direct) id_batch(m, entry, D.nslots, D.ntri, rb0);
#endif
        PTS(6);
        V.st.drawn[entry]++;
        MPR_N2(12 + ei->family, 1);
        V.st.verts += D.nslots; V.st.strips += D.nstrips;
        V.f_strips += D.nstrips;
        if (direct) {
            for (t = 0; t < D.ntri; t++) {
                uint32_t a0 = D.tri[t * 3] + base_v, a1 = D.tri[t * 3 + 1] + base_v, a2 = D.tri[t * 3 + 2] + base_v;
                if (D.trik[t] & 2)
                    continue;
                if (D.trik[t] & 1) { uint32_t x = a0; a0 = a1; a1 = x; }          /* every triangle of a strip gets the winding of the first */
                ib[ni++] = (uint16_t)a0; ib[ni++] = (uint16_t)a1; ib[ni++] = (uint16_t)a2;
            }
            o->bk[bucket].n += ni;
            o->nidx_total += ni;
            o->nv += D.nslots;
            V.frame_v_off += D.nslots * stride;
            V.f_verts += D.nslots; V.f_tris += ni / 3; V.st.tris += ni / 3; V.f_vbytes += D.nslots * stride; V.f_ibytes += ni * 2;
            V.frame_active = 1;
            mp_rbat = 1;
        }
        PTS(7);
        if (V.oracle) {
            Vu1BatchInfo bi;
            memset(&bi, 0, sizeof bi);
            bi.entry = entry; bi.program = prog; bi.family = ei->family; bi.nstrips = D.nstrips; bi.nslots = D.nslots;
            bi.strip_len = D.strip_len; bi.marker = D.marker; bi.verts = vb; bi.uni = uni; bi.nuni = nuni; bi.flat = D.flat; bi.textured = ei->textured;
            bi.prim = prim; bi.tex0 = D.tex0; bi.tops = m->tops;
            bi.ntri = D.ntri; bi.tri = D.tri; bi.trik = D.trik;
            memcpy(bi.cm, &V.P[VQ_CM][0], sizeof bi.cm);
            V.oracle(&bi);
        }
    }
}
