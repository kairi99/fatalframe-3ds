/* Per-tick running hash of the mixed audio (task 2.1b). With a hash file path from the platform
 * (--audio-hash FILE on Linux, sdmc:/zero/audio_hash.txt on 3DS) every 800-frame tick is folded into a 64-bit
 * FNV-1a over the int16 samples (little-endian bytes) and one line "tick hash" is written. The mixer is integer-only, so
 * the hash must be identical on every platform. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "hal.h"
#include "platform.h"

extern const char *plat_audio_hash_path(void) __attribute__((weak));

static FILE *g_f;
static int g_tried;
static uint64_t g_h = 0xcbf29ce484222325ull;
static uint32_t g_lines;

static void close_hash(void)
{
    if (g_f) { fclose(g_f); g_f = 0; }
}

void hal_audio_hash_tick(const int16_t *s, uint32_t frames, uint32_t tick)
{
    uint32_t i, n = frames * 2;
    if (!g_tried) {
        const char *p = plat_audio_hash_path ? plat_audio_hash_path() : 0;
        g_tried = 1;
        if (p && *p) {
            g_f = fopen(p, "w");
            if (!g_f) plat_fatal("audio hash: cannot open %s", p);
            fprintf(g_f, "# tick hash (running FNV-1a over the int16 samples of every tick, see hal/audio_hash.c)\n");
            atexit(close_hash);
        }
    }
    if (!g_f) return;
    for (i = 0; i < n; i++) {
        uint16_t v = (uint16_t)s[i];
        g_h ^= v & 0xff; g_h *= 0x100000001b3ull;
        g_h ^= v >> 8;   g_h *= 0x100000001b3ull;
    }
    fprintf(g_f, "%u %016llx\n", (unsigned)tick, (unsigned long long)g_h);
    if ((++g_lines & 15) == 0) fflush(g_f);
}
