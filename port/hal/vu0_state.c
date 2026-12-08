/* The single global VU0 macro-mode state (see port/compat/port_vu0.h) and the performance-counter stand-in. */
#include "port_vu0.h"

/* vf[0] = (0,0,0,1.0), R = 1.0 bit pattern: same reset state as the EE oracle */
PortVu0 port_vu0 = {
    .vf = { [0] = { .u = { 0, 0, 0, 0x3F800000u } } },
    .vi = { [PVU0_REG_R] = 0x3F800000u },
};

unsigned char port_ee_gpr128[32][16] __attribute__((aligned(16)));

void port_vu0_reset(void)
{
    unsigned char *p = (unsigned char *)&port_vu0;
    unsigned int i;
    for (i = 0; i < sizeof port_vu0; i++) p[i] = 0;
    for (i = 0; i < sizeof port_ee_gpr128; i++) ((unsigned char *)port_ee_gpr128)[i] = 0;
    port_vu0.vf[0].u[3] = PVU0_ONE;
    port_vu0.vi[PVU0_REG_R] = PVU0_ONE;
}

/* scePcGetCounter0 (mfpc, CPU-cycle counter 0). The game only uses it for the debug perf meter
 * (StopPerformanceCounter: perf_sec is displayed, never fed back into logic) and for WaitFrameTop, which spins
 * until (counter / 0x4a2b80) & 1 flips (0x4a2b80 cycles = one 1/60 s frame). A constant would hang the
 * "== 0" spin, so: a deterministic counter that advances 4096 "cycles" per read (no OS clock, reproducible runs;
 * the spin ends after ~1190 reads per half frame). Not thread safe (the game is single-threaded on the EE side). */
static unsigned int pc_counter0;
unsigned int port_pc_counter0(void)
{
    pc_counter0 += 4096;
    return pc_counter0;
}
