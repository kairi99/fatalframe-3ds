/* PICA texture tiling, see bk_c3d_swz.h. */
#include <string.h>
#include "bk_c3d_swz.h"

/* offset inside a tile = Y[y] | X[x]: x bits go to even bit positions, y bits to odd ones */
static const uint8_t XT[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
static const uint8_t YT[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };

static inline uint32_t bswap32(uint32_t v) { return __builtin_bswap32(v); }

void c3d_swz_rgba8(uint32_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph)
{
    uint32_t tx, ty, y, x;
    uint32_t tw = pw >> 3;

    if (w == pw && h == ph) {                         /* fast path: no padding */
        for (ty = 0; ty < (ph >> 3); ty++)
            for (tx = 0; tx < tw; tx++) {
                uint32_t *d = dst + (ty * tw + tx) * 64u;
                for (y = 0; y < 8; y++) {
                    const uint8_t *s = src + ((ph - 1 - (ty * 8 + y)) * w + tx * 8) * 4u;
                    uint32_t *dr = d + YT[y];
                    uint32_t p0, p1, p2, p3, p4, p5, p6, p7;
                    memcpy(&p0, s, 4); memcpy(&p1, s + 4, 4); memcpy(&p2, s + 8, 4); memcpy(&p3, s + 12, 4);
                    memcpy(&p4, s + 16, 4); memcpy(&p5, s + 20, 4); memcpy(&p6, s + 24, 4); memcpy(&p7, s + 28, 4);
                    dr[0]  = bswap32(p0); dr[1]  = bswap32(p1); dr[4]  = bswap32(p2); dr[5]  = bswap32(p3);
                    dr[16] = bswap32(p4); dr[17] = bswap32(p5); dr[20] = bswap32(p6); dr[21] = bswap32(p7);
                }
            }
        return;
    }
    for (y = 0; y < ph; y++)                          /* small textures (< 8 in a dimension): replicate */
        for (x = 0; x < pw; x++) {
            uint32_t p;
            memcpy(&p, src + (((ph - 1 - y) % h) * w + (x % w)) * 4u, 4);
            dst[((y >> 3) * tw + (x >> 3)) * 64u + YT[y & 7] + XT[x & 7]] = bswap32(p);
        }
}

void c3d_swz_5551(uint16_t *dst, const uint16_t *src, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph)
{
    uint32_t tx, ty, y, x;
    uint32_t tw = pw >> 3;

    if (w == pw && h == ph) {
        for (ty = 0; ty < (ph >> 3); ty++)
            for (tx = 0; tx < tw; tx++) {
                uint16_t *d = dst + (ty * tw + tx) * 64u;
                for (y = 0; y < 8; y++) {
                    const uint16_t *s = src + (ph - 1 - (ty * 8 + y)) * w + tx * 8;
                    uint16_t *dr = d + YT[y];
                    dr[0] = s[0]; dr[1] = s[1]; dr[4] = s[2]; dr[5] = s[3];
                    dr[16] = s[4]; dr[17] = s[5]; dr[20] = s[6]; dr[21] = s[7];
                }
            }
        return;
    }
    for (y = 0; y < ph; y++)
        for (x = 0; x < pw; x++)
            dst[((y >> 3) * tw + (x >> 3)) * 64u + YT[y & 7] + XT[x & 7]] = src[((ph - 1 - y) % h) * w + (x % w)];
}
