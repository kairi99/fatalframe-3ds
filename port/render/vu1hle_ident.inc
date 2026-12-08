/* Task 6.4 measurement (compile with -DVU1_IDENT, x86 only, included by vu1hle.c): per drawn batch, is its input identical to the previous drawn frame?
 * akey = descriptor list (source pointer, size, destination relative to TOPS, VIF format and write state), bkey = FNV-1a of all payload bytes,
 * lip = the persistent state the conversion reads besides the bytes (receiver flat facing test). Results printed at exit (ZERO_IDENT_OUT=file).
 * Causes: same | bytes (same address, other bytes) | lip (receiver, only the facing test input changed) | moved (address not drawn in the previous drawn frame, seen earlier) | first. */
#include <stdint.h>
uint32_t vu1_ident_tick;
#define ID_CAUSE_N 5u
static uint64_t id_wb;
static uint64_t CT[65536];                         /* content table: bkey of every batch seen (direct mapped) */
static uint64_t id_cseen[5][ID_CAUSE_N], id_cnew[5][ID_CAUSE_N];
#define IT_SZ 65536u
static struct IdEnt { uint64_t akey, bkey; uint32_t frame, nb, lip; uint8_t *copy; } IT[IT_SZ];
static uint32_t id_prev_frame = 0xffffffffu, id_cur_frame = 0xffffffffu;
#define ID_CAUSE 5u
static const char *const id_cause_nm[ID_CAUSE] = { "same", "bytes", "lip", "moved", "first" };
static struct { uint64_t n, verts, tris, bytes_in, bytes_read, bytes_out, bytes_v, bytes_i; } idc[5][ID_CAUSE];
static uint64_t id_frames, id_role[14][6], id_changed_bytes[14], id_changed_total[14], id_draw_batches;
static uint32_t id_lo = 1300, id_hi = 9999;
static const char *const id_role_nm[6] = { "hdr", "pairs/pos", "tex0", "strips", "mixed", "other" };

static uint64_t id_fnv(uint64_t h, const uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static void id_report(void)
{
    FILE *f = getenv("ZERO_IDENT_OUT") ? fopen(getenv("ZERO_IDENT_OUT"), "w") : stderr;
    static const char *const fam[5] = { "-", "lit", "preset", "caster", "receiver" };
    uint32_t i, c, e;
    uint64_t tn = 0, tn_same = 0;
    if (!f) return;
    fprintf(f, "ident: ticks %u..%u, %llu drawn frames; per drawn frame means\n", id_lo, id_hi, (unsigned long long)id_frames);
    fprintf(f, "family    cause   batches  verts   tris  bytes_in bytes_read bytes_out(v+i)\n");
    for (i = 1; i < 5; i++)
        for (c = 0; c < ID_CAUSE; c++) {
            double d = id_frames ? (double)id_frames : 1.0;
            if (!idc[i][c].n) continue;
            fprintf(f, "%-9s %-6s %8.1f %7.0f %6.0f %9.0f %9.0f %9.0f\n", fam[i], id_cause_nm[c], idc[i][c].n / d, idc[i][c].verts / d, idc[i][c].tris / d,
                    idc[i][c].bytes_in / d, idc[i][c].bytes_read / d, idc[i][c].bytes_out / d);
        }
    for (c = 0; c < ID_CAUSE; c++) {
        uint64_t n = 0, v = 0, t = 0, b = 0, br = 0, bo = 0;
        for (i = 1; i < 5; i++) { n += idc[i][c].n; v += idc[i][c].verts; t += idc[i][c].tris; b += idc[i][c].bytes_in; br += idc[i][c].bytes_read; bo += idc[i][c].bytes_out; }
        tn += n; if (c == 0) tn_same = n;
        fprintf(f, "ALL       %-6s %8.1f %7.0f %6.0f %9.0f %9.0f %9.0f\n", id_cause_nm[c], (double)n / id_frames, (double)v / id_frames, (double)t / id_frames, (double)b / id_frames, (double)br / id_frames, (double)bo / id_frames);
    }
    fprintf(f, "content seen before under any address (per drawn frame; seen / not seen), by family and cause:\n");
    for (i = 1; i < 5; i++)
        for (c = 1; c < ID_CAUSE; c++)
            if (id_cseen[i][c] + id_cnew[i][c]) fprintf(f, "  %-9s %-6s seen %7.1f  new %7.1f\n", fam[i], id_cause_nm[c], (double)id_cseen[i][c] / id_frames, (double)id_cnew[i][c] / id_frames);
    fprintf(f, "same batches: %.2f%% of %llu\n", 100.0 * tn_same / (tn ? tn : 1), (unsigned long long)tn);
    fprintf(f, "changed batches (cause bytes): per entry, changed bytes by descriptor role (hdr, pairs/pos, tex0, strips, mixed, other) as %% of the batch payload bytes that differ\n");
    for (e = 1; e < VU1E_COUNT; e++)
        if (id_changed_total[e]) {
            fprintf(f, "  %-16s differing %llu of %llu payload bytes:", EI[e].name, (unsigned long long)id_changed_bytes[e], (unsigned long long)id_changed_total[e]);
            for (c = 0; c < 6; c++) fprintf(f, " %s=%llu", id_role_nm[c], (unsigned long long)id_role[e][c]);
            fputc('\n', f);
        }
    fprintf(f, "total: bytes read by decode %.0f, bytes written (vertex+index) %.0f per drawn frame\n", (double)id_rb / id_frames, (double)id_wb / id_frames);
    if (f != stderr) fclose(f);
}

static void id_frame(void)
{
    static int reg;
    if (!reg) { reg = 1; atexit(id_report); }
    if (V.frame_no != id_cur_frame) {
        id_prev_frame = id_cur_frame; id_cur_frame = V.frame_no;
        if (vu1_ident_tick >= id_lo && vu1_ident_tick <= id_hi) id_frames++;
    }
}

/* called after build_tris, before indices are emitted */
static void id_batch(const GfxMscal *m, uint32_t entry, uint32_t verts, uint32_t tris, uint64_t rb0)
{
    uint64_t ak = 1469598103934665603ull ^ ((uint64_t)entry << 40), bk = 0xcbf29ce484222325ull;
    uint32_t i, nb = 0, fam = EI[entry].family, lip = 0, cause, h, nd = m->nunp;
    struct IdEnt *e;
    int in_room = vu1_ident_tick >= id_lo && vu1_ident_tick <= id_hi;
    id_frame();
    for (i = 0; i < nd; i++) {
        const GfxUnpack *u = &m->unp[i];
        uint32_t k[8] = { (uint32_t)(uintptr_t)u->data, u->nbytes, u->addr - m->tops, u->vn | u->vl << 4 | u->usn << 8 | u->masked << 9 | u->mode << 10, u->num, u->cl | (uint32_t)u->wl << 16, u->mask, u->nsrc };
        uint32_t j;
        for (j = 0; j < 8; j++) ak = (ak ^ k[j]) * 0x100000001b3ull;
        if (u->masked) for (j = 0; j < 8; j++) ak = (ak ^ (j < 4 ? u->row[j] : u->col[j - 4])) * 0x100000001b3ull;
        bk = id_fnv(bk, u->data, u->nbytes);
        nb += u->nbytes;
    }
    if (EI[entry].family == BK_FAM_RECEIVER && H.flat)
        lip = V.P[VQ_LIP][3] ^ V.P[VQ_LIP + 1][3] * 31u ^ V.P[VQ_LIP + 2][3] * 131u;
    h = (uint32_t)(ak ^ ak >> 32) & (IT_SZ - 1);
    e = &IT[h];                                    /* direct mapped: a collision counts as "first" */
    if (e->akey != ak) { cause = 4; free(e->copy); e->copy = 0; e->akey = 0; }
    else if (e->frame != id_prev_frame) cause = 3;
    else if (e->bkey != bk) cause = 1;
    else if (e->lip != lip) cause = 2;
    else cause = 0;
    {
        uint64_t ck = bk ^ ((uint64_t)nb << 40) ^ ((uint64_t)entry << 56) ^ lip;
        uint32_t ci = (uint32_t)(ck ^ ck >> 29) & 65535u;
        int seen = CT[ci] == ck;
        if (in_room) { if (seen) id_cseen[fam][cause]++; else id_cnew[fam][cause]++; }
        CT[ci] = ck;
    }
    if (in_room) {
        uint64_t vs = (uint64_t)verts * bk_vtx3_stride(fam), ni = 0, t;
        for (t = 0; t < D.ntri; t++) if (!(D.trik[t] & 2)) ni++;
        idc[fam][cause].n++; idc[fam][cause].verts += verts; idc[fam][cause].tris += ni; idc[fam][cause].bytes_in += nb;
        idc[fam][cause].bytes_read += id_rb - rb0; idc[fam][cause].bytes_out += vs + ni * 6;
        id_wb += vs + ni * 6;
        if (cause == 1 && e->copy && e->nb == nb) {
            uint32_t off = 0;
            id_changed_total[entry] += nb;
            for (i = 0; i < nd; i++) {
                const GfxUnpack *u = &m->unp[i];
                uint32_t rel = u->addr - m->tops, role, j, diff = 0;
                for (j = 0; j < u->nbytes; j++) diff += u->data[j] != e->copy[off + j];
                role = rel == 0 && u->num == 1 ? 0 : rel + u->num <= H.A2 ? 1 : rel >= H.A2 && rel + u->num <= H.A ? 2 : rel >= H.A ? 3 : 4;
                id_role[entry][role] += diff; id_changed_bytes[entry] += diff;
                off += u->nbytes;
            }
        }
    }
    if (!e->akey || e->nb != nb) {
        free(e->copy); e->copy = (uint8_t *)(ALLOC_INJ("vu1hle.ident_copy") ? 0 : malloc(nb ? nb : 1));
        if (!e->copy) { ALLOC_FAIL("vu1hle.ident_copy", nb); e->akey = 0; e->nb = 0; return; }   /* statistics only: this unit is "first" next time */
    }
    { uint32_t off = 0; for (i = 0; i < nd; i++) { memcpy(e->copy + off, m->unp[i].data, m->unp[i].nbytes); off += m->unp[i].nbytes; } }
    e->akey = ak; e->bkey = bk; e->frame = id_cur_frame; e->nb = nb; e->lip = lip;
}
