/* Task 7.28: a live map of the current floor for the 3DS bottom screen (key bmap=0|1|2, env ZERO_BMAP, read once; default 0 = off, the game thread returns at the first test).
 *
 * What the game does (ingame/menu/ig_map.c, see docs/phase7/7.28-bottom-map.md): the map is the floor's room sprites, spr_dat[MAP_ID_xx / MAP_AD_xx] (TIM2 pictures of the SMAP pk2,
 * resident at LOAD_ADDRESS_42 from the first ingame load on), drawn at sprite (x, y) + origin, with scale s = scl / 10; the player is the triangle at the origin's world point
 * (pos[0] / 100, 512 - pos[2] * 0.99 / 100) of the sprite space, tip at angle rot[1]. A room is shown when room_pass[id] (the game's own "visited" flag). This file does the same
 * from the same data with a software blitter and draws the picture into a 320x240 RGB565 buffer.
 *
 * Threads. GAME thread: hal_bmap_tick every 6th tick copies ~12 words of state (floor, position, angle, room_pass, the room the player is in) into a seqlock'd sample; it calls two
 * read-only map lookups of the game (GetPointRoomNoFloor, GetRoomIdFromRoomNoFloor, a loop over the floor's rooms) and nothing else. Writes nothing the game reads.
 * RENDER side (backend thread on the console, via plat3ds_bmap_poll): hal_bmap_render reads the sample, decodes the room pictures it needs from the pk2 in EE RAM (read only, once per
 * room and ingame session) and draws the frame. It reads game data only: spr_dat (const), the SMAP pk2 (static after its load; every texture is checked before use), rm_in_flr*, map_svp_pos.
 * Host: ZERO_BMAP_DUMP=<dir> draws on the game thread every 300 ticks and writes bmap_NNNNN.ppm (a test aid; the cost is logged). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "platform.h"
#include "typedefs.h"
#include "enums.h"
#include "addresses.h"
#include "main/glob.h"
#include "graphics/graph2d/tim2.h"
#include "ingame/info/inf_disp.h"
#include "ingame/map/map_ctrl.h"
#include "ingame/map/door_ctl.h"
#include "ingame/menu/ig_map.h"

u_char GetRoomIdFromRoomNoFloor(u_char map, u_char room_no, u_char floor);   /* map_ctrl.c (its prototype is commented out in the header) */
extern MAP_DOOR_POS map_door_pos[77];                                            /* ig_map.c */
extern u_char rm_in_flr0[8], rm_in_flr1[29], rm_in_flr2[12], rm_in_flr3[2];   /* ig_map.c: room ids per floor, 0xff ends */

#define RGB565(r, g, b) ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))
#define BW 320
#define BH 240
#define NSPR (MAP_END - MAP_SEAT_PAPER + 1)
#define SAMPLE_EVERY 6u

typedef struct { volatile uint32_t seq; int ok, floor, here; float x, z, rot; uint32_t pass[2]; uint8_t door[80]; } Sample;   /* door: the game's stts of the doors on the floor (0 = not shown) */
static Sample g_s;
static uint64_t g_tn, g_tus, g_tmax;
static int g_mode = -1;
static const char *g_dump;

void hal_bmap_dump_tick(uint32_t tick);
void hal_bmap_tick(uint32_t tick)
{
    Sample *s = &g_s;
    int i, no;
    uint64_t t0;
    if (g_mode < 0) { const char *e = getenv("ZERO_BMAP"); g_mode = e ? atoi(e) : 0; g_dump = getenv("ZERO_BMAP_DUMP"); if (g_dump && !*g_dump) g_dump = 0; if (g_mode > 0) plat_log("bmap: bottom screen map on, mode %d\n", g_mode); }
    if (g_mode <= 0) return;
    if (g_dump) hal_bmap_dump_tick(tick);
    if (tick % SAMPLE_EVERY) return;
    if (sys_wrk.game_mode == GAME_MODE_INGAME && !(ingame_wrk.mode >= INGAME_MODE_NOMAL && ingame_wrk.mode <= INGAME_MODE_PHOTO_AFTER && ingame_wrk.mode != INGAME_MODE_AREA_MOVE)) return;   /* loads and area changes: the map data may be half there, the picture stays */
    t0 = plat_time_us();
    __atomic_store_n(&s->seq, s->seq + 1u, __ATOMIC_RELEASE);               /* odd: being written */
    s->ok = sys_wrk.game_mode == GAME_MODE_INGAME;
    if (!s->ok) { __atomic_store_n(&s->seq, s->seq + 1u, __ATOMIC_RELEASE); return; }                                         /* title and menus: a dark screen, no lookups */
    s->floor = map_wrk.floor;
    s->x = plyr_wrk.move_box.pos[0]; s->z = plyr_wrk.move_box.pos[2]; s->rot = plyr_wrk.move_box.rot[1];
    s->pass[0] = s->pass[1] = 0;
    for (i = 0; i < 42; i++) if (IsRoomPass((u_char)i)) s->pass[i >> 5] |= 1u << (i & 31);
    no = GetPointRoomNoFloor(plyr_wrk.move_box.pos[0] + 0.0f, plyr_wrk.move_box.pos[2] + 0.0f, map_wrk.floor);
    s->here = no == 0xff ? -1 : GetRoomIdFromRoomNoFloor(MAP_ROOM_DAT, (u_char)no, map_wrk.floor);
    for (i = 0; i < 77; i++) { DOOR_STTS_MAP d; s->door[i] = map_door_pos[i].flr == map_wrk.floor && GetDoorSttsForMap(&d, map_door_pos[i].id, map_door_pos[i].flr) ? (uint8_t)d.stts : 0; }
    __atomic_store_n(&s->seq, s->seq + 1u, __ATOMIC_RELEASE);
    g_tn++; g_tus += plat_time_us() - t0; if (plat_time_us() - t0 > g_tmax) g_tmax = plat_time_us() - t0;
    if (g_tn % 600 == 0) plat_log("bmap: game thread sample: %u us mean, %u us max over %u samples\n", (unsigned)(g_tus / g_tn), (unsigned)g_tmax, (unsigned)g_tn);
}

int hal_bmap_on(void) { return g_mode > 0; }
int hal_bmap_mode(void) { return g_mode; }

/* ---- room pictures: spr_dat rectangle of a TIM2 picture of the pk2, RGBA bytes with alpha 0..128 (the GS scale) ---- */
typedef struct { int state; int w, h; uint32_t *px; } Img;      /* state 0 not tried, 1 ok, 2 failed */
static Img g_img[NSPR];
/* Static memory, not malloc: the game's heap addresses end up in EE RAM (the state hash), so nothing here may move them. All 49 room pictures are 740 KB; one floor needs less. */
static uint32_t g_paper[160 * 112] __attribute__((aligned(16)));
static uint8_t g_arena[640 * 1024] __attribute__((aligned(16)));
static uint32_t g_arena_used;
static int g_full_logged;
static int g_floor = -1;
static uint32_t g_decode_n, g_decode_us, g_img_bytes;

static TIM2_PICTUREHEADER *find_tim2(uint64_t tex0)
{
    uint8_t *pk = (uint8_t *)(uintptr_t)LOAD_ADDRESS_42;
    int n = ((int *)pk)[0], i;
    if (n <= 0 || n > 400) return 0;
    for (i = 0; i < n; i++) {
        TIM2_PICTUREHEADER *ph;
        uint8_t *f = pk + ((int *)pk)[4 + i];
        if (memcmp(f, "TIM2", 4)) continue;
        ph = Tim2GetPictureHeader(f, 0);
        if (ph && (uint64_t)ph->GsTex0 == tex0) return ph;
    }
    return 0;
}

static uint32_t texel(TIM2_PICTUREHEADER *ph, const uint8_t *img, const uint8_t *clut, int x, int y)
{
    int w = ph->ImageWidth, t = y * w + x, n;
    uint32_t a = 0x80, r, g, b;
    switch (ph->ImageType) {
    case TIM2_RGB16: { uint32_t v = img[t * 2] | (img[t * 2 + 1] << 8); r = (v << 3) & 0xf8; g = (v >> 2) & 0xf8; b = (v >> 7) & 0xf8; a = (v >> 8) & 0x80; return r | g << 8 | b << 16 | a << 24; }
    case TIM2_RGB24: return img[t * 3] | img[t * 3 + 1] << 8 | img[t * 3 + 2] << 16 | 0x80u << 24;
    case TIM2_RGB32: return img[t * 4] | img[t * 4 + 1] << 8 | img[t * 4 + 2] << 16 | (uint32_t)img[t * 4 + 3] << 24;
    case TIM2_IDTEX4: n = (x & 1) ? img[t / 2] >> 4 : img[t / 2] & 15; break;
    case TIM2_IDTEX8: n = img[t]; break;
    default: return 0;
    }
    if (!clut || n >= ph->ClutColors) return 0;
    if ((ph->ImageType == TIM2_IDTEX8 && !(ph->ClutType & 0x40)) || (ph->ImageType == TIM2_IDTEX4 && (ph->ClutType & 0x40))) {   /* GS CLUT order (Tim2GetClutColor) */
        if ((n & 31) >= 8 && (n & 31) < 16) n += 8; else if ((n & 31) >= 16 && (n & 31) < 24) n -= 8;
    }
    switch (ph->ClutType & 0x3f) {
    case TIM2_RGB16: { uint32_t v = clut[n * 2] | (clut[n * 2 + 1] << 8); r = (v << 3) & 0xf8; g = (v >> 2) & 0xf8; b = (v >> 7) & 0xf8; a = (v >> 8) & 0x80; break; }
    case TIM2_RGB24: r = clut[n * 3]; g = clut[n * 3 + 1]; b = clut[n * 3 + 2]; break;
    case TIM2_RGB32: r = clut[n * 4]; g = clut[n * 4 + 1]; b = clut[n * 4 + 2]; a = clut[n * 4 + 3]; break;
    default: return 0;
    }
    return r | g << 8 | b << 16 | a << 24;
}

static Img *get_img(int spr)
{
    Img *im = &g_img[spr - MAP_SEAT_PAPER];
    const SPRT_DAT *sd = &spr_dat[spr];
    TIM2_PICTUREHEADER *ph;
    const uint8_t *img, *clut;
    int x, y, w, h;
    uint64_t t0;
    if (im->state) return im->state == 1 ? im : 0;
    t0 = plat_time_us();
    ph = find_tim2(sd->tex0);                                  /* not found (the pk2 is not loaded yet): tried again at the next frame */
    if (!ph) return 0;
    img = Tim2GetImage(ph, 0); clut = Tim2GetClut(ph);
    w = sd->w; h = sd->h;
    if (!img || !(ph->ImageType >= 1 && ph->ImageType <= 5) || sd->u + w > ph->ImageWidth || sd->v + h > ph->ImageHeight || w <= 0 || h <= 0 || w > 1024 || h > 1024) { im->state = 2; return 0; }
    if (spr == MAP_SEAT_PAPER && w * h <= 160 * 112) im->px = g_paper;
    else if (spr != MAP_SEAT_PAPER && g_arena_used + (uint32_t)w * h * 4u <= sizeof g_arena) { im->px = (uint32_t *)(g_arena + g_arena_used); g_arena_used += (uint32_t)w * h * 4u; }
    else { if (!g_full_logged) { g_full_logged = 1; plat_log("bmap: picture memory full (%u KiB used), rooms missing\n", (unsigned)(g_arena_used / 1024u)); } return 0; }
    for (y = 0; y < h; y++) for (x = 0; x < w; x++) im->px[y * w + x] = texel(ph, img, clut, sd->u + x, sd->v + y);
    im->w = w; im->h = h; im->state = 1;
    g_decode_n++; g_img_bytes = g_arena_used; g_decode_us += (uint32_t)(plat_time_us() - t0);
    return im;
}

/* The sprite the game draws for room id on floor flr (MapChrSet), or -1 */
static int room_spr(int id, int flr)
{
    switch (id) {
    case 3:  return flr == 1 ? MAP_ID_03 : flr == 2 ? MAP_AD_03 : -1;
    case 8:  return flr == 1 ? MAP_ID_08 : flr == 2 ? MAP_AD_08 : -1;
    case 9:  return flr == 1 ? MAP_ID_09 : flr == 2 ? MAP_AD_09 : -1;
    case 14: return flr == 1 ? MAP_ID_14 : flr == 2 ? MAP_AD_14 : -1;
    case 17: return flr == 1 ? MAP_ID_17 : flr == 2 ? MAP_AD_17 : -1;
    case 20: return flr == 2 ? MAP_AD_20 : flr == 3 ? MAP_ID_20 : -1;
    case 29: return flr == 0 ? MAP_AD_29 : flr == 1 ? MAP_ID_29 : -1;
    default: return MAP_ID_00 + id;
    }
}

/* ---- drawing ---- */
static inline uint16_t mix565(uint16_t d, uint32_t px, uint32_t tint)    /* px = RGBA bytes (a 0..128), tint = 0..256 per channel packed 3 x 9 bits is overkill: r unchanged, g and b scaled by tint/256 */
{
    uint32_t a = px >> 24, r = px & 255, g = (px >> 8) & 255, b = (px >> 16) & 255, dr, dg, db;
    if (a > 128) a = 128;
    g = g * tint >> 8; b = b * tint >> 8;
    dr = (d >> 11) << 3; dg = ((d >> 5) & 63) << 2; db = (d & 31) << 3;
    dr = (r * a + dr * (128 - a)) >> 7; dg = (g * a + dg * (128 - a)) >> 7; db = (b * a + db * (128 - a)) >> 7;
    return (uint16_t)((dr >> 3) << 11 | (dg >> 2) << 5 | (db >> 3));
}

static void blit(uint16_t *d, const Img *im, float ox, float oy, float s, uint32_t tint)
{
    int x0 = (int)floorf(ox), y0 = (int)floorf(oy), x1 = (int)ceilf(ox + im->w * s), y1 = (int)ceilf(oy + im->h * s), dx, dy;
    int sx[BW];
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > BW) x1 = BW;
    if (y1 > BH) y1 = BH;
    if (x0 >= x1 || y0 >= y1) return;
    for (dx = x0; dx < x1; dx++) { int u = (int)((dx + 0.5f - ox) / s); sx[dx] = u < 0 ? 0 : u >= im->w ? im->w - 1 : u; }
    for (dy = y0; dy < y1; dy++) {
        int v = (int)((dy + 0.5f - oy) / s);
        const uint32_t *row = im->px + (size_t)(v < 0 ? 0 : v >= im->h ? im->h - 1 : v) * im->w;
        uint16_t *o = d + dy * BW;
        for (dx = x0; dx < x1; dx++) {
            uint32_t p = row[sx[dx]];
            if (p >> 24 >= 128 && tint == 256) o[dx] = RGB565(p & 255, (p >> 8) & 255, (p >> 16) & 255);     /* opaque: the common case (the paper) */
            else if (p >> 24) o[dx] = mix565(o[dx], p, tint);
        }
    }
}

static void disc(uint16_t *d, float cx, float cy, float r, uint16_t c)
{
    int x, y;
    for (y = (int)(cy - r); y <= (int)(cy + r); y++) for (x = (int)(cx - r); x <= (int)(cx + r); x++)
        if (x >= 0 && x < BW && y >= 0 && y < BH && (x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy) <= r * r) d[y * BW + x] = c;
}

static void tri(uint16_t *d, const float *vx, const float *vy, uint16_t c)
{
    int minx = BW, maxx = -1, miny = BH, maxy = -1, i, x, y;
    for (i = 0; i < 3; i++) { int a = (int)floorf(vx[i]), b = (int)ceilf(vx[i]), e = (int)floorf(vy[i]), f = (int)ceilf(vy[i]); if (a < minx) minx = a; if (b > maxx) maxx = b; if (e < miny) miny = e; if (f > maxy) maxy = f; }
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx >= BW) maxx = BW - 1;
    if (maxy >= BH) maxy = BH - 1;
    for (y = miny; y <= maxy; y++) for (x = minx; x <= maxx; x++) {
        float px = x + 0.5f, py = y + 0.5f, e0 = (vx[1] - vx[0]) * (py - vy[0]) - (vy[1] - vy[0]) * (px - vx[0]), e1 = (vx[2] - vx[1]) * (py - vy[1]) - (vy[2] - vy[1]) * (px - vx[1]), e2 = (vx[0] - vx[2]) * (py - vy[2]) - (vy[0] - vy[2]) * (px - vx[2]);
        if ((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0)) d[y * BW + x] = c;
    }
}

static uint64_t g_n, g_us, g_max_us;
static Sample g_last;
static int g_have_last, g_pending;

/* Draws the map into dst (BW x BH RGB565, row-major). Returns 1 when dst holds a new picture, 0 when nothing changed since the last call (dst untouched). */
int hal_bmap_render(uint16_t *dst)
{
    Sample s;
    uint32_t q;
    uint64_t t0;
    const u_char *list;
    float s16 = g_mode >= 2 ? 0.5f : 1.0f, cx, cy;
    int i, k;
    do { q = __atomic_load_n(&g_s.seq, __ATOMIC_ACQUIRE); s = g_s; } while ((q & 1) || q != __atomic_load_n(&g_s.seq, __ATOMIC_ACQUIRE));
    if (q == 0) return 0;
    if (g_have_last && !g_pending && !memcmp(&s.ok, &g_last.ok, sizeof s - offsetof(Sample, ok))) return 0;
    t0 = plat_time_us();
    g_pending = 0;
    {   /* paper: the tile follows the map */
        const Img *p = s.ok ? get_img(MAP_SEAT_PAPER) : 0;
        for (i = 0; i < BW * BH; i++) dst[i] = RGB565(0x30, 0x26, 0x1c);
        if (p) {
            float tw = p->w * s16, th = p->h * s16, ox = fmodf(BW / 2 - s.x / 100.0f * s16, tw), oy = fmodf(BH / 2 - (512.0f - s.z * 0.99f / 100.0f) * s16, th);
            int tx, ty;
            if (ox > 0) ox -= tw;
            if (oy > 0) oy -= th;
            for (ty = 0; ty < (int)(BH / th) + 2; ty++) for (tx = 0; tx < (int)(BW / tw) + 2; tx++) blit(dst, p, ox + tx * tw, oy + ty * th, s16, 256);
        }
    }
    if (!s.ok || s.floor < 0 || s.floor > 3) goto out;
    if (s.floor != g_floor) {                                                  /* only the current floor's rooms are held (a floor is ~30 pictures of ~10 KB) */
        for (i = 1; i < NSPR; i++) if (g_img[i].px && g_img[i].px != g_paper) memset(&g_img[i], 0, sizeof g_img[i]);
        g_arena_used = 0; g_img_bytes = 0; g_full_logged = 0;
        g_floor = s.floor;
    }
    cx = s.x / 100.0f; cy = 512.0f - s.z * 0.99f / 100.0f;                    /* the sprite-space point that sits in the middle of the screen */
    list = s.floor == 0 ? rm_in_flr0 : s.floor == 1 ? rm_in_flr1 : s.floor == 2 ? rm_in_flr2 : rm_in_flr3;
    for (k = 0; list[k] != 0xff; k++) {
        int id = list[k], sp;
        const Img *im;
        if (id >= 42 || !(s.pass[id >> 5] >> (id & 31) & 1)) continue;
        sp = room_spr(id, s.floor);
        if (sp < MAP_ID_00 || sp > MAP_END) continue;
        if (!(im = get_img(sp))) { g_pending = 1; continue; }
        blit(dst, im, BW / 2 + (spr_dat[sp].x - cx) * s16, BH / 2 + (spr_dat[sp].y - cy) * s16, s16, id == s.here ? 150 : 256);
    }
    for (i = 0; i < 77; i++) {                                                 /* doors: the game's coloured bars, 22 x 8 units at scale s / 3, turned by rt degrees */
        static const uint16_t col[5] = { 0, RGB565(0xff, 0x60, 0x60), RGB565(0xff, 0xff, 0x60), RGB565(0x91, 0xff, 0x84), RGB565(0x80, 0x80, 0x80) };
        float dx0, dy0, hw = (i >= 5 && i <= 10 ? 33.0f : 22.0f) / 3.0f * s16 * 1.5f / 2.0f, hh = 8.0f / 3.0f * s16 * 1.5f / 2.0f, c, sn;
        int x, y;
        if (s.door[i] < 1 || s.door[i] > 4) continue;
        dx0 = BW / 2 + (map_door_pos[i].px - cx) * s16; dy0 = BH / 2 + (512.0f - map_door_pos[i].py - cy) * s16;
        c = cosf(map_door_pos[i].rt * 3.14159265f / 180.0f); sn = sinf(map_door_pos[i].rt * 3.14159265f / 180.0f);
        for (y = (int)(dy0 - hw - 1); y <= (int)(dy0 + hw + 1); y++) for (x = (int)(dx0 - hw - 1); x <= (int)(dx0 + hw + 1); x++) {
            float u = (x + 0.5f - dx0) * c - (y + 0.5f - dy0) * sn, v = (x + 0.5f - dx0) * sn + (y + 0.5f - dy0) * c;
            if (x >= 0 && x < BW && y >= 0 && y < BH && fabsf(u) <= hw && fabsf(v) <= hh) dst[y * BW + x] = col[s.door[i]];
        }
    }
    for (i = 0; i < 7; i++) {                                                  /* save points of visited rooms (the game: LIFEBAR_WAKU_3 icon, here a ring) */
        int id = map_svp_pos[i].room;
        if (map_svp_pos[i].flr != s.floor || id >= 42 || !(s.pass[id >> 5] >> (id & 31) & 1)) continue;
        disc(dst, BW / 2 + (map_svp_pos[i].px / 100.0f - cx) * s16, BH / 2 + (512.0f - map_svp_pos[i].py / 100.0f - cy) * s16, 4.5f, RGB565(0x2d, 0xdf, 0xdf));
        disc(dst, BW / 2 + (map_svp_pos[i].px / 100.0f - cx) * s16, BH / 2 + (512.0f - map_svp_pos[i].py / 100.0f - cy) * s16, 2.0f, RGB565(0x20, 0x30, 0x30));
    }
    {   /* the player: the game's triangle (tip 7, back 4 units at scale 1.5), in pixels */
        float vx[3], vy[3], a, rr[3] = { 11.0f, 6.0f, 6.0f };
        for (i = 0; i < 3; i++) { a = s.rot - i * (2.0f * 3.14159265f / 3.0f); vx[i] = BW / 2 + 1.0f + rr[i] * sinf(a); vy[i] = BH / 2 - rr[i] * cosf(a); }
        tri(dst, vx, vy, RGB565(0xff, 0x0b, 0x00));
        disc(dst, BW / 2 + 1.0f, BH / 2, 1.5f, RGB565(0xff, 0xff, 0xff));
    }
    for (i = 0; i < 4; i++) {                                                  /* floor: four pips, the player's floor filled */
        int x, y;
        for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) if (i == s.floor || x == 0 || y == 0 || x == 7 || y == 7) dst[(6 + y) * BW + 6 + i * 12 + x] = i == s.floor ? RGB565(0xff, 0xe0, 0x60) : RGB565(0x90, 0x80, 0x60);
    }
out:
    g_last = s; g_have_last = 1;
    t0 = plat_time_us() - t0;
    g_n++; g_us += t0; if (t0 > g_max_us) g_max_us = t0;
    if ((g_n & (g_n - 1)) == 0 || g_n % 100 == 0)
        plat_log("bmap: %u frames, mean %u us, max %u us per frame (decode %u pictures, %u us, %u KiB held)\n", (unsigned)g_n, (unsigned)(g_us / g_n), (unsigned)g_max_us, (unsigned)g_decode_n, (unsigned)g_decode_us, (unsigned)(g_img_bytes / 1024u));
    return 1;
}

/* host test aid: ZERO_BMAP_DUMP=<dir> */
void hal_bmap_dump_tick(uint32_t tick)
{
    static uint16_t buf[BW * BH];
    static int n;
    char name[512];
    FILE *f;
    int i;
    if (g_mode <= 0 || !g_dump || tick % 300u || !hal_bmap_render(buf)) return;
    snprintf(name, sizeof name, "%s/bmap_%05d.ppm", g_dump, n++);
    if (!(f = fopen(name, "wb"))) return;
    fprintf(f, "P6\n%d %d\n255\n", BW, BH);
    for (i = 0; i < BW * BH; i++) { uint8_t c[3] = { (uint8_t)((buf[i] >> 11) << 3), (uint8_t)(((buf[i] >> 5) & 63) << 2), (uint8_t)((buf[i] & 31) << 3) }; fwrite(c, 1, 3, f); }
    fclose(f);
}
