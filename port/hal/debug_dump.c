/* Debug aid (task 2.1): dump the program's writable static data (.data + .bss, which holds the game's globals and the
 * 32 MB EE RAM block) at chosen ticks, so a Linux run and a 3DS run can be diffed variable by variable
 * (tools/3ds/state_diff.py maps the dumps to symbols with each build's ELF).
 *   ZERO_DUMP_TICKS=1285,1286   ZERO_DUMP_FILE=prefix  (files: prefix_<tick>.bin)
 *   ZERO_DUMP_LO / ZERO_DUMP_HI hex addresses; default: Linux __data_start.._end, ARM: LO required, HI = __end__.
 * File: 16-byte header "ZSTATE\0\0", u32 lo, u32 hi, then the bytes. Called from gfx_trace_tick once per tick. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "hal.h"
#include "../compat/port_addr.h"

#if defined(__arm__)
extern char __end__[];
#else
extern char __data_start[] __attribute__((weak));
extern char _end[] __attribute__((weak));
#endif

/* task 8.4, ZERO_PHOTO_DUMP=prefix: at the 2nd, 3rd... screen read the game uses as data the photo work area (EE 0x1e90000: header + 384x128 PSMCT16) still holds the previous photo (the read itself
 * overwrites it: buf and the work area are the same memory in the original); written to prefix_<n>.bin, 0x18010 bytes. */
void hal_debug_photo_dump(uint32_t n)
{
    const char *pre = getenv("ZERO_PHOTO_DUMP");
    char path[200];
    FILE *f;
    if (!pre) return;
    snprintf(path, sizeof path, "%s_%u.bin", pre, (unsigned)n);
    if ((f = fopen(path, "wb"))) { fwrite(&port_ee_ram[0x1e90000], 1, 0x18010, f); fclose(f); plat_log("debug dump: photo work area -> %s\n", path); }
}

#ifdef PORT_HC   /* task 6.65: tools/port/hostcount */
void hc_tick(uint32_t);
#endif
void hal_route_log_tick(uint32_t tick);   /* route_log.c */
void hal_soak_log_tick(uint32_t tick);    /* soak_log.c (task 6.96) */
void hal_enefire_tick(uint32_t tick);     /* enefire_trap.c (task 7.12) */
void hal_debug_dump_tick(uint32_t tick)
{
    hal_route_log_tick(tick);
    hal_soak_log_tick(tick);
    hal_enefire_tick(tick);
#ifdef PORT_HC
    hc_tick(tick);
#endif
    static int init, ndump;
    static uint32_t ticks[16];
    static const char *prefix;
    uint32_t i;

    if (!init) {
        const char *t = getenv("ZERO_DUMP_TICKS");
        init = 1;
        prefix = getenv("ZERO_DUMP_FILE");
        while (t && *t && ndump < 16) {
            ticks[ndump++] = (uint32_t)strtoul(t, (char **)&t, 0);
            if (*t == ',') t++;
        }
        if (!prefix) ndump = 0;
    }
    for (i = 0; i < (uint32_t)ndump; i++) {
        if (ticks[i] == tick) {
            char path[300];
            uintptr_t lo, hi;
            FILE *f;
            unsigned char hdr[16];
            const char *e;
#if defined(__arm__)
            lo = 0; hi = (uintptr_t)__end__;
#else
            lo = (uintptr_t)__data_start; hi = (uintptr_t)_end;
#endif
            if ((e = getenv("ZERO_DUMP_LO"))) lo = (uintptr_t)strtoul(e, 0, 16);
            if ((e = getenv("ZERO_DUMP_EE"))) {          /* task 8.4: ZERO_DUMP_EE=0xADDR,len: the bytes at that EE address instead (the photo work area is 0x1e90000, 0x18010 bytes) */
                char *end;
                unsigned long a = strtoul(e, &end, 0), n = *end == ',' ? strtoul(end + 1, 0, 0) : 0;
                if (n && a + n <= PORT_EE_RAM_SIZE) { lo = (uintptr_t)&port_ee_ram[a]; hi = lo + n; }
            }
            if ((e = getenv("ZERO_DUMP_HI"))) hi = (uintptr_t)strtoul(e, 0, 16);
            if (!lo || hi <= lo) { plat_log("debug dump: no address range (set ZERO_DUMP_LO)\n"); return; }
            snprintf(path, sizeof path, "%s_%u.bin", prefix, (unsigned)tick);
            f = fopen(path, "wb");
            if (!f) { plat_log("debug dump: cannot open %s\n", path); return; }
            memset(hdr, 0, 16);
            memcpy(hdr, "ZSTATE", 6);
            memcpy(hdr + 8, &(uint32_t){(uint32_t)lo}, 4);
            memcpy(hdr + 12, &(uint32_t){(uint32_t)hi}, 4);
            fwrite(hdr, 1, 16, f);
            fwrite((const void *)lo, 1, hi - lo, f);
            fclose(f);
            plat_log("debug dump: tick %u -> %s (0x%x..0x%x)\n", (unsigned)tick, path, (unsigned)lo, (unsigned)hi);
        }
    }
}
