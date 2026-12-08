/* Task 6.68 (ZERO_UPBENCH=1, 3ds key upbench, default off): start-up micro-benchmark of the GS-model write kernels and the upload compare kernel, on the render thread's core (gfxq_setup runs it on a short-lived
 * thread created like the render thread and joins it; without a render thread it runs on the calling thread). Included at the end of gfx_gsmem.c (it times the static kernels).
 * Synthetic data: pseudo-random bytes made at run time, no game data. Every timed pass is cold: a 3 MB read sweep first (more than the 2 MB L2), and the passes walk distinct slots of 3 MB source buffers and
 * of the 4 MiB model, so each rectangle's bytes come from main memory as in the game. Result: microseconds per KB of upload bytes written (write) or compared (compare), per shape.
 *   wr lines: "chg" = the model holds other random data before the pass (every word changes), "same" = the same rectangles written again (no word changes); old = the write path before task 6.68,
 *             new = the current kernels, new+pld1 / new+pld3 = with the uppld write prefetch bits 1 / 1+2 (key uppld), memcpy = a plain copy of the same bytes into the model area (the floor).
 *   cmp lines: samples = the 32-byte samples of an upload of 64 KB as up_same takes them, prefetch `ahead` KiB ahead (2 is the code of task 6.16) against loading one word of each side per sample (touch);
 *             full = mem_eq over n bytes, uppld bit 2 off / on, against loading one word per 32 bytes of each side (touch).
 * Times are those of the device that runs it: on the emulator they are not console times. The model is reset afterwards (the benchmark runs before the game touches it). */
extern __typeof__(plat_time_us) plat_time_us __attribute__((weak));
#define UB_REG (3u << 20)
typedef struct { const char *name; gu32 psm, w, h; } UbShape;
static volatile gu32 ub_sink;
static gu64 ub_now(void) { return plat_time_us ? plat_time_us() : 0; }
static void ub_fill(gu8 *p, gu32 n, gu32 seed)
{
    gu32 i, s = seed;
    for (i = 0; i + 4 <= n; i += 4) { s = s * 1664525u + 1013904223u; *(gu32 *)(p + i) = s ^ (s >> 15); }
}
static void ub_sweep(const gu8 *fl)
{
    gu32 k, s = 0;
    for (k = 0; k < UB_REG; k += 32) s += fl[k];
    ub_sink += s;
}
static double ub_us_per_kb(gu64 t0, gu64 t1, gu64 bytes) { return t1 > t0 && bytes ? (double)(t1 - t0) * 1024.0 / (double)bytes : 0.0; }

static void ub_write_shape(const UbShape *sh, gu8 *sa, gu8 *sb, const gu8 *fl)
{
    gu32 bits = gsmem_psm_bits(sh->psm), sz = (gu32)(((gu64)sh->w * sh->h * bits + 7) >> 3), stride = (sz + 63u) & ~63u, K = UB_REG / stride, pages, pw, ph, bw, k, v, pass;
    double r[5][2];
    char line[420];
    switch (sh->psm) {
    case 2: pw = 64; ph = 64; bw = (sh->w + 63) / 64; break;
    case 19: pw = 128; ph = 64; bw = 2 * ((sh->w + 127) / 128); break;
    case 20: pw = 128; ph = 128; bw = 2 * ((sh->w + 127) / 128); break;
    default: pw = 64; ph = 32; bw = (sh->w + 63) / 64; break;
    }
    pages = ((sh->w + pw - 1) / pw) * ((sh->h + ph - 1) / ph);
    if (K > 256) K = 256;
    if (K * pages > GSM_PAGES) K = GSM_PAGES / pages;
    for (v = 0; v < 5; v++) {
        int new_ = v >= 1 && v <= 3;
        for (k = 0; k < K; k++) {                                   /* the model holds the other data (also the first pass of the plain copy) */
            if (v == 4) break;
            if (new_) gsmem_write_host(sh->psm, k * pages * 32, bw, 0, 0, sh->w, sh->h, sa + (size_t)k * stride, sz);
            else gsmem_write_host_old(sh->psm, k * pages * 32, bw, 0, 0, sh->w, sh->h, sa + (size_t)k * stride, sz);
        }
        gsmem_set_uppld(v == 2 ? 1 : v == 3 ? 3 : 0);
        for (pass = 0; pass < 2; pass++) {                           /* 0: chg, 1: same */
            gu64 t0, t1;
            ub_sweep(fl);
            t0 = ub_now();
            for (k = 0; k < K; k++) {
                if (v == 4) memcpy((gu8 *)mem + (size_t)k * pages * 8192u, sb + (size_t)k * stride, sz);
                else if (new_) gsmem_write_host(sh->psm, k * pages * 32, bw, 0, 0, sh->w, sh->h, sb + (size_t)k * stride, sz);
                else gsmem_write_host_old(sh->psm, k * pages * 32, bw, 0, 0, sh->w, sh->h, sb + (size_t)k * stride, sz);
            }
            t1 = ub_now();
            r[v][pass] = ub_us_per_kb(t0, t1, (gu64)K * sz);
        }
    }
    gsmem_set_uppld(0);
    snprintf(line, sizeof line, "upbench wr %-12s %2ux%-4u %5.1f KB: old %6.2f|%6.2f new %6.2f|%6.2f new+pld1 %6.2f|%6.2f new+pld3 %6.2f|%6.2f memcpy %6.2f us/KB (chg|same)\n", sh->name, 0u + sh->w, sh->h,
             (double)K * sz / 1024.0, r[0][0], r[0][1], r[1][0], r[1][1], r[2][0], r[2][1], r[3][0], r[3][1], r[4][0]);
    plat_log("%s", line);
}

static void ub_cmp(gu8 *sa, gu8 *sb, const gu8 *fl)
{
    static const gu32 ahead[4] = { 0, 2, 4, 8 }, ns[3] = { 1024, 4096, 65536 };
    double r[4], touch, look, f[3][3];
    gu32 K = UB_REG / 65536u, u, o, v, i, bad = 0;
    gu64 t0, t1;
    char line[420];
    memcpy(sb, sa, UB_REG);
    for (v = 0; v < 6; v++) {                                        /* 0..3 the sample loop of up_same with the prefetch `ahead` samples ahead, 4 = one word of each side per sample, 5 = the samples of the next upload prefetched while this one is compared (not in the product) */
        ub_sweep(fl);
        t0 = ub_now();
        for (u = 0; u < K; u++) {
            const gu8 *a = sa + (size_t)u * 65536u, *b = sb + (size_t)u * 65536u;
            gu32 s = 0;
            if (v == 5 && u + 1 < K) for (o = 0; o + 32 <= 65536u; o += 1024) { __builtin_prefetch(a + 65536u + o); __builtin_prefetch(b + 65536u + o); }
            for (o = 0; o + 32 <= 65536u; o += 1024) {
                if (v < 4 && ahead[v]) { __builtin_prefetch(a + o + ahead[v] * 1024u); __builtin_prefetch(b + o + ahead[v] * 1024u); }
                if (v == 4) s += *(const gu32 *)(a + o) + *(const gu32 *)(b + o);
                else if (!mem_eq(a + o, b + o, 32)) bad++;
            }
            if ((v < 4 || v == 5) && !mem_eq(a + 65536u - 64, b + 65536u - 64, 64)) bad++;
            ub_sink += s;
        }
        t1 = ub_now();
        if (v < 4) r[v] = ub_us_per_kb(t0, t1, (gu64)K * (64u * 32u + 64u)); else if (v == 4) touch = ub_us_per_kb(t0, t1, (gu64)K * (64u * 32u + 64u)); else look = ub_us_per_kb(t0, t1, (gu64)K * (64u * 32u + 64u));
    }
    snprintf(line, sizeof line, "upbench cmp samples 64 KB uploads (32 B per KiB): prefetch ahead 0 / 2 (task 6.16) / 4 / 8 KiB: %.2f / %.2f / %.2f / %.2f us per KB compared; touch only %.2f; next upload's samples prefetched a whole upload ahead %.2f; %.2f us per sample at 2\n", r[0], r[1], r[2], r[3], touch, look,
             r[1] * (2112.0 / 1024.0) / 65.0);
    plat_log("%s", line);
    for (i = 0; i < 3; i++) {
        gu32 n = ns[i], Kn = UB_REG / n;
        for (v = 0; v < 3; v++) {                                    /* 0 plain loop, 1 uppld bit 2, 2 one word per 32 bytes of each side */
            gsmem_set_uppld(v == 1 ? 4 : 0);
            ub_sweep(fl);
            t0 = ub_now();
            for (u = 0; u < Kn; u++) {
                const gu8 *a = sa + (size_t)u * n, *b = sb + (size_t)u * n;
                if (v < 2) { if (!mem_eq(a, b, n)) bad++; }
                else { gu32 s = 0; for (o = 0; o < n; o += 32) s += *(const gu32 *)(a + o) + *(const gu32 *)(b + o); ub_sink += s; }
            }
            t1 = ub_now();
            f[i][v] = ub_us_per_kb(t0, t1, (gu64)Kn * n);
        }
    }
    gsmem_set_uppld(0);
    snprintf(line, sizeof line, "upbench cmp full: n=1024 %.2f|%.2f (touch %.2f), n=4096 %.2f|%.2f (%.2f), n=65536 %.2f|%.2f (%.2f) us per KB compared, plain|uppld bit 2%s\n", f[0][0], f[0][1], f[0][2], f[1][0], f[1][1], f[1][2], f[2][0], f[2][1],
             f[2][2], bad ? " MISMATCH" : "");
    plat_log("%s", line);
}

void gsmem_upbench(void)
{
    static const UbShape sh[] = {
        { "CT32 room", 0, 64, 128 }, { "CT32 clut", 0, 16, 16 }, { "CT32 rows", 0, 128, 100 }, { "T8 sheet", 19, 512, 64 }, { "T8", 19, 128, 128 }, { "T8 partial", 19, 210, 84 },
        { "T4 font", 20, 512, 64 }, { "T4", 20, 128, 128 }, { "CT16", 2, 128, 64 } };
    gu8 *ra = (gu8 *)malloc(UB_REG + 64), *rb = (gu8 *)malloc(UB_REG + 64), *rf = (gu8 *)malloc(UB_REG + 64), *sa, *sb, *fl;
    gu32 i;
    if (!plat_time_us || !ra || !rb || !rf) { plat_log("upbench: no clock or out of memory, skipped\n"); free(ra); free(rb); free(rf); return; }
    sa = (gu8 *)(((uintptr_t)ra + 63u) & ~(uintptr_t)63); sb = (gu8 *)(((uintptr_t)rb + 63u) & ~(uintptr_t)63); fl = (gu8 *)(((uintptr_t)rf + 63u) & ~(uintptr_t)63);
    ub_fill(sa, UB_REG, 12345u); ub_fill(sb, UB_REG, 777u); memset(fl, 1, UB_REG);
    gsmem_reset();
    plat_log("upbench (task 6.68): GS-model write + upload compare kernels, cold (3 MB sweep before every pass), pseudo-random data, us per KB of upload bytes; times of the device it runs on\n");
    for (i = 0; i < sizeof sh / sizeof sh[0]; i++) ub_write_shape(&sh[i], sa, sb, fl);
    ub_cmp(sa, sb, fl);
    gsmem_reset();
    free(ra); free(rb); free(rf);
}
