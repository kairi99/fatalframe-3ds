/* SPU2 software model (task 5.1). Integer only, deterministic, no host calls.
 *
 * Behaviour reference: PCSX2 pcsx2/SPU2/ (Mixer.cpp: ADPCM decode, decode FIFO, NextA/loop/ENDX handling, voice and core
 * mixing, topology; ADSR.cpp: envelope + volume slide; spu2sys.cpp: power-on state, MMIX gates, KON/KOFF latching, IRQ;
 * interpolate_table.h: Gaussian table). Read for behaviour; code written from scratch. The table is a numeric fact and is
 * regenerated independently by tools/sound/gen_gauss.py (identical to PCSX2's 256x4 values, checked).
 *
 * What is modelled
 *  - 2 cores x 24 voices, 2 MiB RAM addressed in 16-bit words internally (NextA, IRQA, SSA are word addresses; the API is bytes).
 *  - Per output frame (48 kHz): latched KOFF then KON are applied, then every voice of both cores is advanced, in this order:
 *    volume slide, block header read (flags, LSA update, IRQ test), decode 4 samples into a 32-entry FIFO when fewer than
 *    13 are buffered, 4-point Gaussian interpolation of the FIFO at SP bits 4..11, ADSR step, volume, pitch accumulate.
 *    Voices that are stopped keep advancing NextA, setting ENDX and raising IRQs like the hardware/PCSX2.
 *  - ADPCM: filters 0..4 (id > 4 is treated as filter 0), flags bit0 end, bit1 loop/repeat, bit2 start. End block: ENDX set,
 *    NextA = LSA, voice stopped unless the repeat bit is set. Start block sets LSA unless LSA was written since key-on.
 *  - ADSR with the real rate formulas (counter 0x8000, shift/step, exponential increase slows above 0x6000, exponential
 *    decrease scales by level). Key-off during attack/decay/sustain jumps to release; release at 0 stops the voice.
 *  - Volumes: fixed (value<<1, bit14 = phase invert) and the sweep modes (bit15 enables; the game never uses them).
 *  - Topology: core 0 -> (MVOL0) -> core 1 external input (AVOL1, gated by core 1 MMIX bits) -> core 1 MVOL -> DAC.
 *    Core 0 reaches the DAC ONLY through core 1 (as in PCSX2). Power-on (= after sceSdInit) MMIX: core0 0xFF0, core1 0xFFC
 *    (core 1 takes core 0 into its dry path), VMIXL/R/EL/ER = all voices, VOLs 0, MVOL 0, EVOL 0, AVOL/BVOL 0x7FFF.
 *  - Reverb: NOT implemented. Wet bus (VMIXEL/ER) goes to spu2_set_reverb_hook() when the core has effects enabled; output is
 *    added after EVOL. Without a hook the wet signal is dropped.
 *  - IRQ: raised (once, latched until IRQ is disabled) when an enabled core's IRQA equals the block address of any voice
 *    (either core) at the header read, or NextA word address, or a DMA write touches the word.
 * Not modelled (the game never uses them): noise (NON), pitch modulation (PMON) are accepted and ignored; ADMA/core input
 *  (BlockTrans streams: the movie player's sceSdRemote path), SPDIF, core mute bit (PCSX2 ignores it too), the voice-1/3 and
 *  output-area write-back into sound RAM (only matters to games that monitor those areas), DMA timing (writes are instant).
 */
#include <string.h>
#include "spu2.h"

#define NV SPU2_NVOICES
#define RAM_WORDS 0x100000u
#define WMASK 0xFFFFFu

enum { PH_STOP = 0, PH_ATTACK, PH_DECAY, PH_SUSTAIN, PH_RELEASE };

typedef struct { uint16_t reg; uint32_t counter; int32_t value; } vslide_t;
typedef struct { int decr, exp, shift, step, target; uint32_t cinc; int32_t linc; } phase_t; /* cinc/linc: counter and level increments (6.2: cached) */

typedef struct {
    vslide_t vol[2];
    uint16_t pitch, adsr1, adsr2;
    uint32_t ssa, lsa, nax;
    int lsa_manual;
    int phase;
    uint32_t env_counter;
    int32_t env;
    phase_t ph[5];
    uint8_t flags;      /* scratch: header flags of the block read at the last frame (generic path only; always re-read before use) */
    int32_t prev1, prev2, outx;
    uint32_t sp, decw, decr;
    int16_t fifo[32];
    int16_t sbuf[28];
    int sbuf_ok;
} voice_t;

typedef struct {
    voice_t v[NV];
    vslide_t mvol[2];
    int32_t evol[2], avol[2], bvol[2];
    uint32_t vmix[4];
    uint32_t mmix, non, pmon, endx, kon, koff;
    int irq_on, irq_status, fx_on, mute;
    uint32_t irqa;
} core_t;

static core_t g_core[2];
#ifdef PORT_EE_HEAP
static uint8_t *g_ram;              /* 2 MiB sound RAM, allocated by spu2_init (task 2.1b heap variant) */
extern void *port_big_alloc(unsigned long bytes, unsigned long align);
#define RAM_BYTES SPU2_RAM_SIZE
#else
static uint8_t g_ram[SPU2_RAM_SIZE] __attribute__((aligned(16)));
#define RAM_BYTES sizeof g_ram
#endif
static uint32_t g_irq_taken;
static spu2_reverb_fn g_reverb;
static spu2_kon_trace_fn g_trace;
static spu2_stats_t g_stats;
static int g_render = 1;   /* 0: advance all state the IOP module can observe, but generate no samples (benchmark) */

static const int16_t g_gauss[1024] = {
    4807, 22963, 4871, -1,
    4744, 22962, 4935, -1,
    4681, 22960, 5000, -1,
    4619, 22957, 5065, -1,
    4557, 22953, 5131, -1,
    4495, 22948, 5197, -1,
    4435, 22942, 5264, -1,
    4374, 22935, 5332, -1,
    4315, 22927, 5399, -1,
    4255, 22918, 5468, -1,
    4197, 22908, 5536, -1,
    4138, 22897, 5606, -1,
    4081, 22885, 5676, -1,
    4023, 22872, 5746, -1,
    3967, 22857, 5817, -1,
    3910, 22842, 5888, -1,
    3855, 22826, 5959, 0,
    3799, 22809, 6032, 0,
    3745, 22791, 6104, 0,
    3691, 22772, 6177, 0,
    3637, 22752, 6251, 0,
    3584, 22731, 6325, 0,
    3531, 22709, 6400, 0,
    3479, 22686, 6475, 1,
    3427, 22662, 6550, 1,
    3376, 22637, 6626, 1,
    3325, 22611, 6702, 1,
    3275, 22584, 6779, 2,
    3225, 22556, 6856, 2,
    3176, 22527, 6934, 2,
    3128, 22498, 7012, 3,
    3079, 22467, 7091, 3,
    3032, 22435, 7170, 3,
    2985, 22402, 7249, 4,
    2938, 22369, 7329, 4,
    2892, 22334, 7409, 5,
    2846, 22299, 7490, 5,
    2801, 22262, 7571, 6,
    2756, 22225, 7653, 7,
    2712, 22187, 7735, 7,
    2668, 22148, 7817, 8,
    2624, 22107, 7900, 9,
    2582, 22066, 7983, 9,
    2539, 22025, 8066, 10,
    2497, 21982, 8150, 11,
    2456, 21938, 8234, 12,
    2415, 21893, 8319, 13,
    2374, 21848, 8404, 14,
    2334, 21801, 8489, 15,
    2295, 21754, 8575, 16,
    2256, 21706, 8661, 17,
    2217, 21657, 8748, 18,
    2179, 21607, 8834, 19,
    2141, 21556, 8922, 21,
    2104, 21505, 9009, 22,
    2067, 21452, 9097, 24,
    2031, 21399, 9185, 25,
    1995, 21345, 9273, 27,
    1959, 21290, 9362, 28,
    1924, 21235, 9451, 30,
    1890, 21178, 9541, 32,
    1856, 21121, 9630, 33,
    1822, 21063, 9720, 35,
    1789, 21004, 9811, 37,
    1756, 20944, 9901, 39,
    1723, 20884, 9992, 41,
    1691, 20822, 10083, 44,
    1660, 20760, 10174, 46,
    1628, 20698, 10266, 48,
    1598, 20634, 10358, 51,
    1567, 20570, 10450, 53,
    1537, 20505, 10542, 56,
    1508, 20439, 10635, 58,
    1479, 20373, 10727, 61,
    1450, 20306, 10820, 64,
    1422, 20238, 10913, 67,
    1394, 20169, 11007, 70,
    1366, 20100, 11100, 73,
    1339, 20030, 11194, 77,
    1312, 19959, 11288, 80,
    1286, 19888, 11382, 84,
    1260, 19816, 11476, 87,
    1234, 19744, 11571, 91,
    1209, 19671, 11665, 95,
    1184, 19597, 11760, 99,
    1160, 19522, 11855, 103,
    1136, 19447, 11950, 107,
    1112, 19372, 12045, 111,
    1089, 19295, 12140, 116,
    1066, 19219, 12236, 120,
    1043, 19141, 12331, 125,
    1020, 19063, 12427, 130,
    999, 18985, 12522, 135,
    977, 18905, 12618, 140,
    956, 18826, 12714, 145,
    935, 18746, 12809, 150,
    914, 18665, 12905, 156,
    894, 18584, 13001, 161,
    874, 18502, 13097, 167,
    854, 18420, 13193, 173,
    835, 18337, 13289, 179,
    816, 18254, 13385, 186,
    797, 18170, 13481, 192,
    779, 18086, 13577, 199,
    761, 18001, 13673, 205,
    743, 17916, 13769, 212,
    726, 17830, 13865, 219,
    708, 17744, 13961, 227,
    692, 17658, 14056, 234,
    675, 17571, 14152, 242,
    659, 17484, 14248, 250,
    643, 17396, 14343, 257,
    627, 17308, 14439, 266,
    612, 17220, 14534, 274,
    597, 17131, 14630, 283,
    582, 17042, 14725, 291,
    567, 16953, 14820, 300,
    553, 16863, 14915, 309,
    539, 16773, 15010, 319,
    525, 16682, 15104, 328,
    512, 16592, 15199, 338,
    498, 16500, 15293, 348,
    485, 16409, 15387, 358,
    473, 16317, 15481, 369,
    460, 16226, 15575, 379,
    448, 16133, 15669, 390,
    436, 16041, 15762, 401,
    424, 15948, 15855, 412,
    412, 15855, 15948, 424,
    401, 15762, 16041, 436,
    390, 15669, 16133, 448,
    379, 15575, 16226, 460,
    369, 15481, 16317, 473,
    358, 15387, 16409, 485,
    348, 15293, 16500, 498,
    338, 15199, 16592, 512,
    328, 15104, 16682, 525,
    319, 15010, 16773, 539,
    309, 14915, 16863, 553,
    300, 14820, 16953, 567,
    291, 14725, 17042, 582,
    283, 14630, 17131, 597,
    274, 14534, 17220, 612,
    266, 14439, 17308, 627,
    257, 14343, 17396, 643,
    250, 14248, 17484, 659,
    242, 14152, 17571, 675,
    234, 14056, 17658, 692,
    227, 13961, 17744, 708,
    219, 13865, 17830, 726,
    212, 13769, 17916, 743,
    205, 13673, 18001, 761,
    199, 13577, 18086, 779,
    192, 13481, 18170, 797,
    186, 13385, 18254, 816,
    179, 13289, 18337, 835,
    173, 13193, 18420, 854,
    167, 13097, 18502, 874,
    161, 13001, 18584, 894,
    156, 12905, 18665, 914,
    150, 12809, 18746, 935,
    145, 12714, 18826, 956,
    140, 12618, 18905, 977,
    135, 12522, 18985, 999,
    130, 12427, 19063, 1020,
    125, 12331, 19141, 1043,
    120, 12236, 19219, 1066,
    116, 12140, 19295, 1089,
    111, 12045, 19372, 1112,
    107, 11950, 19447, 1136,
    103, 11855, 19522, 1160,
    99, 11760, 19597, 1184,
    95, 11665, 19671, 1209,
    91, 11571, 19744, 1234,
    87, 11476, 19816, 1260,
    84, 11382, 19888, 1286,
    80, 11288, 19959, 1312,
    77, 11194, 20030, 1339,
    73, 11100, 20100, 1366,
    70, 11007, 20169, 1394,
    67, 10913, 20238, 1422,
    64, 10820, 20306, 1450,
    61, 10727, 20373, 1479,
    58, 10635, 20439, 1508,
    56, 10542, 20505, 1537,
    53, 10450, 20570, 1567,
    51, 10358, 20634, 1598,
    48, 10266, 20698, 1628,
    46, 10174, 20760, 1660,
    44, 10083, 20822, 1691,
    41, 9992, 20884, 1723,
    39, 9901, 20944, 1756,
    37, 9811, 21004, 1789,
    35, 9720, 21063, 1822,
    33, 9630, 21121, 1856,
    32, 9541, 21178, 1890,
    30, 9451, 21235, 1924,
    28, 9362, 21290, 1959,
    27, 9273, 21345, 1995,
    25, 9185, 21399, 2031,
    24, 9097, 21452, 2067,
    22, 9009, 21505, 2104,
    21, 8922, 21556, 2141,
    19, 8834, 21607, 2179,
    18, 8748, 21657, 2217,
    17, 8661, 21706, 2256,
    16, 8575, 21754, 2295,
    15, 8489, 21801, 2334,
    14, 8404, 21848, 2374,
    13, 8319, 21893, 2415,
    12, 8234, 21938, 2456,
    11, 8150, 21982, 2497,
    10, 8066, 22025, 2539,
    9, 7983, 22066, 2582,
    9, 7900, 22107, 2624,
    8, 7817, 22148, 2668,
    7, 7735, 22187, 2712,
    7, 7653, 22225, 2756,
    6, 7571, 22262, 2801,
    5, 7490, 22299, 2846,
    5, 7409, 22334, 2892,
    4, 7329, 22369, 2938,
    4, 7249, 22402, 2985,
    3, 7170, 22435, 3032,
    3, 7091, 22467, 3079,
    3, 7012, 22498, 3128,
    2, 6934, 22527, 3176,
    2, 6856, 22556, 3225,
    2, 6779, 22584, 3275,
    1, 6702, 22611, 3325,
    1, 6626, 22637, 3376,
    1, 6550, 22662, 3427,
    1, 6475, 22686, 3479,
    0, 6400, 22709, 3531,
    0, 6325, 22731, 3584,
    0, 6251, 22752, 3637,
    0, 6177, 22772, 3691,
    0, 6104, 22791, 3745,
    0, 6032, 22809, 3799,
    0, 5959, 22826, 3855,
    -1, 5888, 22842, 3910,
    -1, 5817, 22857, 3967,
    -1, 5746, 22872, 4023,
    -1, 5676, 22885, 4081,
    -1, 5606, 22897, 4138,
    -1, 5536, 22908, 4197,
    -1, 5468, 22918, 4255,
    -1, 5399, 22927, 4315,
    -1, 5332, 22935, 4374,
    -1, 5264, 22942, 4435,
    -1, 5197, 22948, 4495,
    -1, 5131, 22953, 4557,
    -1, 5065, 22957, 4619,
    -1, 5000, 22960, 4681,
    -1, 4935, 22962, 4744,
    -1, 4871, 22963, 4807,
};


uint8_t *spu2_ram(void) { return g_ram; }
const int16_t *spu2_gauss_table(void) { return g_gauss; }
const spu2_stats_t *spu2_stats(void) { return &g_stats; }
void spu2_set_render(int on) { g_render = on != 0; }
void spu2_stats_reset(void) { memset(&g_stats, 0, sizeof g_stats); }
void spu2_set_reverb_hook(spu2_reverb_fn fn) { g_reverb = fn; }
void spu2_set_kon_trace(spu2_kon_trace_fn fn) { g_trace = fn; }

static int imax(int a, int b) { return a > b ? a : b; }
static int32_t clampi(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int32_t sext16(int32_t v) { return (int16_t)v; }

/* ---------------------------------------------------------------- ADSR cache */
static void adsr_cache(voice_t *v)
{
    uint32_t r = (uint32_t)v->adsr1 | ((uint32_t)v->adsr2 << 16);
    int sus_level = r & 15, dec_shift = (r >> 4) & 15, att_step = (r >> 8) & 3, att_shift = (r >> 10) & 31, att_mode = (r >> 15) & 1;
    int rel_shift = (r >> 16) & 31, rel_mode = (r >> 21) & 1, sus_step = (r >> 22) & 3, sus_shift = (r >> 24) & 31;
    int sus_dir = (r >> 30) & 1, sus_mode = (r >> 31) & 1;
    phase_t *p = v->ph;
    int i;
    p[PH_ATTACK].decr = 0; p[PH_ATTACK].exp = att_mode; p[PH_ATTACK].shift = att_shift; p[PH_ATTACK].step = 7 - att_step; p[PH_ATTACK].target = 0x7FFF;
    p[PH_DECAY].decr = 1; p[PH_DECAY].exp = 1; p[PH_DECAY].shift = dec_shift; p[PH_DECAY].step = -8; p[PH_DECAY].target = (sus_level + 1) << 11;
    p[PH_SUSTAIN].decr = sus_dir; p[PH_SUSTAIN].exp = sus_mode; p[PH_SUSTAIN].shift = sus_shift;
    p[PH_SUSTAIN].step = sus_dir ? ~(7 - sus_step) : 7 - sus_step; p[PH_SUSTAIN].target = 0;
    p[PH_RELEASE].decr = 1; p[PH_RELEASE].exp = rel_mode; p[PH_RELEASE].shift = rel_shift; p[PH_RELEASE].step = -8; p[PH_RELEASE].target = 0;
    for (i = PH_ATTACK; i <= PH_RELEASE; i++) { /* depend only on shift and step: computed here instead of every envelope tick */
        p[i].cinc = 0x8000u >> imax(0, p[i].shift - 11);
        p[i].linc = p[i].step * (1 << imax(0, 11 - p[i].shift));
    }
}

/* one envelope tick on caller-held state (6.2: locals of the voice loop); returns 0 when the voice must stop */
static inline __attribute__((always_inline)) int adsr_step(const phase_t *ph, int *phase, uint32_t *ctr, int32_t *env)
{
    const phase_t *p = &ph[*phase];
    uint32_t cinc = p->cinc;
    int32_t linc = p->linc;
    if (p->exp) {
        if (!p->decr && *env > 0x6000) cinc >>= 2;
        if (p->decr) linc = (int16_t)((linc * *env) >> 15);
    }
    if (cinc < 1) cinc = 1;
    *ctr += cinc;
    if (*ctr >= 0x8000u) {
        *ctr = 0;
        *env = clampi(*env + linc, 0, 0x7FFF);
    }
    if (*phase == PH_SUSTAIN) return *env != 0;
    if ((!p->decr && *env >= p->target) || (p->decr && *env <= p->target)) (*phase)++;
    return *phase <= PH_RELEASE;
}

/* ---------------------------------------------------------------- volume slide */
static void vs_set(vslide_t *s, uint16_t r)
{
    s->reg = r;
    if (!(r & 0x8000)) s->value = sext16((int32_t)((uint32_t)r << 1));
}

static void vs_tick(vslide_t *s)
{
    int step, shift, phase, decr, exp, ss;
    uint32_t cinc;
    int32_t linc;
    if (!(s->reg & 0x8000)) return;
    step = s->reg & 3; shift = (s->reg >> 2) & 31; phase = (s->reg >> 12) & 1; decr = (s->reg >> 13) & 1; exp = (s->reg >> 14) & 1;
    ss = 7 - step;
    if (decr) ss = ~ss;
    cinc = 0x8000u >> imax(0, shift - 11);
    linc = ss * (1 << imax(0, 11 - shift));
    if (exp) {
        if (!decr && s->value > 0x6000) cinc >>= 2;
        if (decr) linc = (int16_t)((linc * s->value) >> 15);
    }
    if (step != 3 && shift != 0x1F && cinc < 1) cinc = 1;
    s->counter += cinc;
    if (!(exp && decr)) linc = phase ? -linc : linc;
    if (s->counter >= 0x8000u) {
        s->counter = 0;
        if (!decr) s->value = clampi(s->value + linc, -32768, 32767);
        else {
            int32_t lo = phase ? -32768 : 0, hi = phase ? 0 : 32767;
            if (exp) { lo = 0; hi = 32767; }
            s->value = clampi(s->value + linc, lo, hi);
        }
    }
}

/* ---------------------------------------------------------------- ADPCM */
static const int32_t k_f0[5] = { 0, 60, 115, 98, 122 };
static const int32_t k_f1[5] = { 0, 0, -52, -55, -60 };

int spu2_adpcm_decode_block(const uint8_t *b, int *hist1, int *hist2, int16_t out[28])
{
    int shift = (b[0] & 15) + 16, id = (b[0] >> 4) & 15, i, n = 0;
    int32_t p1 = id > 4 ? 0 : k_f0[id], p2 = id > 4 ? 0 : k_f1[id];
    int32_t h1 = *hist1, h2 = *hist2;
    for (i = 2; i < 16; i++) {
        int32_t d, pcm, pcm2;
        d = (int32_t)((uint32_t)b[i] << 28);
        pcm = clampi((d >> shift) + ((p1 * h1 + p2 * h2 + 32) >> 6), -0x8000, 0x7FFF);
        out[n++] = (int16_t)pcm;
        d = (int32_t)(((uint32_t)b[i] << 24) & 0xF0000000u);
        pcm2 = clampi((d >> shift) + ((p1 * pcm + p2 * h1 + 32) >> 6), -0x8000, 0x7FFF);
        out[n++] = (int16_t)pcm2;
        h2 = pcm; h1 = pcm2;
    }
    *hist1 = h1; *hist2 = h2;
    return b[1];
}

/* ---------------------------------------------------------------- IRQ */
static void irq_hit(int c)
{
    if (g_core[c].irq_on && !g_core[c].irq_status) { g_core[c].irq_status = 1; g_irq_taken |= 1u << c; }
}
static void irq_check_word(uint32_t w)
{
    if (g_core[0].irq_on && g_core[0].irqa == w) irq_hit(0);
    if (g_core[1].irq_on && g_core[1].irqa == w) irq_hit(1);
}
uint32_t spu2_irq_take(void) { uint32_t r = g_irq_taken; g_irq_taken = 0; return r; }
void spu2_irq_enable(int c, int on)
{
    g_core[c].irq_on = on != 0;
    if (!on) g_core[c].irq_status = 0;
}
void spu2_irq_addr(int c, uint32_t byte) { g_core[c].irqa = (byte >> 1) & WMASK; }
void spu2_effect_enable(int c, int on) { g_core[c].fx_on = on != 0; }
void spu2_mute(int c, int on) { g_core[c].mute = on != 0; /* ignored by the mixer, as in PCSX2 */ }

/* ---------------------------------------------------------------- register API */
static void voice_reset(voice_t *v)
{
    memset(v, 0, sizeof *v);
    v->pitch = 0x3FFF; v->ssa = 0x2800; v->lsa = 0x2800; v->nax = 0x2801;
    adsr_cache(v);
}

void spu2_init(void)
{
    int c, i;
#ifdef PORT_EE_HEAP
    if (!g_ram) g_ram = port_big_alloc(RAM_BYTES, 16);
#endif
    memset(g_ram, 0, RAM_BYTES);
    memset(g_core, 0, sizeof g_core);
    for (c = 0; c < 2; c++) {
        core_t *k = &g_core[c];
        for (i = 0; i < NV; i++) voice_reset(&k->v[i]);
        k->avol[0] = k->avol[1] = k->bvol[0] = k->bvol[1] = 0x7FFF;
        for (i = 0; i < 4; i++) k->vmix[i] = 0xFFFFFF;
        k->mmix = c ? 0xFFC : 0xFF0;
        k->endx = 0xFFFFFF;
        k->irqa = 0x800;
    }
    g_irq_taken = 0;
    spu2_stats_reset();
}

void spu2_voice_write(int c, int vi, int reg, uint16_t val)
{
    voice_t *v = &g_core[c].v[vi];
    switch (reg) {
    case SPU2_VOLL: vs_set(&v->vol[0], val); break;
    case SPU2_VOLR: vs_set(&v->vol[1], val); break;
    case SPU2_PITCH: v->pitch = val; break;
    case SPU2_ADSR1: v->adsr1 = val; adsr_cache(v); break;
    case SPU2_ADSR2: v->adsr2 = val; adsr_cache(v); break;
    case SPU2_ENVX: v->env = val; break;
    default: break;
    }
}

uint16_t spu2_voice_read(int c, int vi, int reg)
{
    voice_t *v = &g_core[c].v[vi];
    switch (reg) {
    case SPU2_VOLL: return v->vol[0].reg;
    case SPU2_VOLR: return v->vol[1].reg;
    case SPU2_PITCH: return v->pitch;
    case SPU2_ADSR1: return v->adsr1;
    case SPU2_ADSR2: return v->adsr2;
    case SPU2_ENVX: return (uint16_t)v->env;
    case SPU2_VOLXL: return (uint16_t)v->vol[0].value;
    case SPU2_VOLXR: return (uint16_t)v->vol[1].value;
    }
    return 0;
}

void spu2_voice_set_ssa(int c, int vi, uint32_t byte) { g_core[c].v[vi].ssa = (byte >> 1) & 0xFFFF8u; }
void spu2_voice_set_lsa(int c, int vi, uint32_t byte) { voice_t *v = &g_core[c].v[vi]; v->lsa = (byte >> 1) & 0xFFFF8u; v->lsa_manual = 1; }
uint32_t spu2_voice_get_nax(int c, int vi) { return (g_core[c].v[vi].nax << 1) & 0x1FFFFFu; }

void spu2_core_write(int c, int reg, uint16_t val)
{
    core_t *k = &g_core[c];
    switch (reg) {
    case SPU2_MVOLL: vs_set(&k->mvol[0], val); break;
    case SPU2_MVOLR: vs_set(&k->mvol[1], val); break;
    case SPU2_EVOLL: k->evol[0] = sext16(val); break;
    case SPU2_EVOLR: k->evol[1] = sext16(val); break;
    case SPU2_AVOLL: k->avol[0] = sext16(val); break;
    case SPU2_AVOLR: k->avol[1] = sext16(val); break;
    case SPU2_BVOLL: k->bvol[0] = sext16(val); break;
    case SPU2_BVOLR: k->bvol[1] = sext16(val); break;
    default: break;
    }
}

void spu2_mask_set(int c, int which, uint32_t m)
{
    core_t *k = &g_core[c];
    switch (which) {
    case SPU2_M_VMIXL: case SPU2_M_VMIXR: case SPU2_M_VMIXEL: case SPU2_M_VMIXER: k->vmix[which] = m & 0xFFFFFF; break;
    case SPU2_M_MMIX: k->mmix = m & (c ? 0xFFF : 0xFF0); break;
    case SPU2_M_NON: k->non = m & 0xFFFFFF; break;
    case SPU2_M_PMON: k->pmon = m & 0xFFFFFF; break;
    }
}

uint32_t spu2_mask_get(int c, int which)
{
    core_t *k = &g_core[c];
    switch (which) {
    case SPU2_M_VMIXL: case SPU2_M_VMIXR: case SPU2_M_VMIXEL: case SPU2_M_VMIXER: return k->vmix[which];
    case SPU2_M_MMIX: return k->mmix;
    case SPU2_M_NON: return k->non;
    case SPU2_M_PMON: return k->pmon;
    }
    return 0;
}

void spu2_kon(int c, uint32_t m) { g_core[c].kon |= m & 0xFFFFFF; }
void spu2_koff(int c, uint32_t m) { g_core[c].koff |= m & 0xFFFFFF; }
uint32_t spu2_endx(int c) { return g_core[c].endx; }
void spu2_endx_clear(int c, uint32_t m) { g_core[c].endx &= ~m; }

void spu2_dma_write(int c, uint32_t byte, const void *src, uint32_t n)
{
    uint32_t i;
    const uint8_t *s = (const uint8_t *)src;
    (void)c;
    for (i = 0; i < n; i++) {
        uint32_t a = (byte + i) & (SPU2_RAM_SIZE - 1);
        if (!(a & 1)) irq_check_word(a >> 1);
        g_ram[a] = s[i];
    }
}

void spu2_dma_read(int c, uint32_t byte, void *dst, uint32_t n)
{
    uint32_t i;
    uint8_t *d = (uint8_t *)dst;
    (void)c;
    for (i = 0; i < n; i++) d[i] = g_ram[(byte + i) & (SPU2_RAM_SIZE - 1)];
}

/* ---------------------------------------------------------------- mixer */
static void voice_start(int c, int vi)
{
    voice_t *v = &g_core[c].v[vi];
    if (v->ssa & 7) v->ssa = (v->ssa + 8) & 0xFFFF8u;
    v->phase = PH_ATTACK; v->env_counter = 0; v->env = 0;
    v->lsa_manual = 0;
    v->sp = 0; v->flags = 0;
    v->nax = v->ssa | 1;
    v->prev1 = v->prev2 = 0;
    v->sbuf_ok = 0; v->decr = v->decw = 0;
    g_stats.kon_count[c]++;
    if (g_trace)
        g_trace(c, vi, v->ssa << 1, v->pitch, v->vol[0].reg, v->vol[1].reg, v->adsr1, v->adsr2);
}


static int32_t apply(int32_t data, int32_t vol) { return (vol * data) >> 15; }

static int32_t clamp16(int32_t v)
{
    if (v < -32768) { g_stats.clipped++; return -32768; }
    if (v > 32767) { g_stats.clipped++; return 32767; }
    return v;
}

/* ---------------------------------------------------------------- voice stepping (6.2)
 * The reference model advances every voice of both cores once per output frame, voice after voice (see the header comment).
 * Within one spu2_mix call nothing else can touch SPU2 state (register writes, DMA, KON/KOFF, IRQ enable/address and the sound
 * RAM contents only change between calls), and voices do not read each other's state, so the order "frame outer, voice inner"
 * and "voice outer, frame inner" give the same final state and the same per-frame sums. The only shared writes are
 * monotonic: ENDX bits, the IRQ latch, counters; their order is irrelevant. Voice-major order lets one voice run its frames
 * with every field in a local (registers) and every call-invariant value (pitch, sweep flags, vmix bits, IRQ addresses)
 * hoisted, which is the whole saving. */
#define BLK 256                              /* frames per block */
static int32_t g_acc[2][4][BLK];             /* per core: dry L, dry R, wet L, wet R, per frame */
static uint32_t g_ia[2];                     /* armed IRQ word per core, 0xFFFFFFFF = none (disabled, or already latched) */

static void irq_arm(void)
{
    int c;
    for (c = 0; c < 2; c++) g_ia[c] = (g_core[c].irq_on && !g_core[c].irq_status) ? g_core[c].irqa : 0xFFFFFFFFu;
}
/* a word fetched by a voice matches an armed address: latch, as irq_hit does (a latched core stays latched until
 * spu2_irq_enable(c, 0), so it is disarmed for the rest of the call) */
static void irq_slow(uint32_t w)
{
    int c;
    for (c = 0; c < 2; c++)
        if (g_ia[c] == w) { g_core[c].irq_status = 1; g_irq_taken |= 1u << c; g_ia[c] = 0xFFFFFFFFu; }
}
#define IRQCHK(w) do { uint32_t w_ = (w); if (w_ == ia0 || w_ == ia1) { irq_slow(w_); ia0 = g_ia[0]; ia1 = g_ia[1]; } } while (0)

/* A stopped voice (phase STOP, no volume sweep) only moves its read position: SP/decode FIFO bookkeeping, NAX, LSA, ENDX, the IRQ
 * tests and, at a non-repeating end block, ENVX = 0. None of it depends on the frame in which a decode happens, only on how many
 * decodes happen, so the n frames are done in two steps.
 *  A. The decode schedule (decode when 12 or fewer samples are buffered, one per frame) and SP/DECR/DECW are pure arithmetic on
 *     the pitch: a 9-instruction loop gives the decode count D, the final SP/DECR/DECW and whether the last frame decoded.
 *  B. The D decodes are walked a block at a time (7 decodes per block): IRQ test of every word the per-frame code would test
 *     (range compare first, exact only when an armed address is inside), flags and LSA from the block header, end block handling.
 * The header test/flags/LSA of a block run at every frame start in the per-frame code; repeating them within one block is
 * idempotent (same RAM, same latch), so one per visited block gives the same state. A block entered by the very last decode is
 * visited by no later frame of this call and is therefore not tested (it is, at the first frame of the next call, as before). */
static void run_stopped(core_t *k, voice_t *v, int vi, int n, uint32_t pitch)
{
    uint32_t nax = v->nax, decw = v->decw, decr = v->decr, sp = v->sp, lsa = v->lsa, endx = 0, D = 0, left, last = 0;
    uint32_t ia0 = g_ia[0], ia1 = g_ia[1];
    int32_t env = v->env, d = (int32_t)(decw - decr);
    int check = 1;
    const uint8_t *ram = g_ram;
    /* closed form of the frame loop "decode iff d = DECW-DECR <= 12; then SP += pitch, DECR += SP >> 12". With C(f) = (SP + f*pitch) >> 12
     * consumed before frame f, the decodes in the first f frames are min(f, max(0, ((12 - d0 + C(f-1)) >> 2) + 1)): the allowed count
     * grows by at most 1 per frame (pitch < 4 samples per frame) and one decode per frame is the other limit. Checked against the
     * frame loop on 4*10^7 random (d0, SP, pitch, n) by port/tests/sound/check_stopped_closed_form.c. */
    {
        int32_t u = ((12 - d + (int32_t)((sp + (uint32_t)(n - 1) * pitch) >> 12)) >> 2) + 1;
        int32_t u1 = n >= 2 ? ((12 - d + (int32_t)((sp + (uint32_t)(n - 2) * pitch) >> 12)) >> 2) + 1 : 0;
        D = (uint32_t)(u > 0 ? (u < n ? u : n) : 0);
        last = D - (uint32_t)(u1 > 0 ? (u1 < n - 1 ? u1 : n - 1) : 0);
        sp += (uint32_t)n * pitch;
        decr += sp >> 12;
        sp &= 0xFFF;
    }
    decw += 4 * D;
    left = D;
    for (;;) {
        uint32_t blkw = nax & 0xFFFF8u, m, take;
        int flags = ram[(blkw << 1) + 1];
        if (check) {
            IRQCHK(blkw);
            if ((flags & 4) && !v->lsa_manual) lsa = blkw;
        }
        if (!left) break;
        m = nax & 7;                         /* 1..7: the position is never on a header word between frames */
        take = 8 - m;
        if (left < take) take = left;
        if ((uint32_t)(ia0 - nax) < take || (uint32_t)(ia1 - nax) < take) {
            uint32_t j;
            for (j = 0; j < take; j++) IRQCHK(nax + j);
        }
        nax = (nax + take) & WMASK;
        left -= take;
        check = 1;
        if ((nax & 7) == 0) {
            if (flags & 1) {
                endx |= 1u << vi;
                nax = lsa;
                if (!(flags & 2)) env = 0;
            }
            IRQCHK(nax); nax = (nax + 1) & WMASK;
            v->sbuf_ok = 0;
            if (!left && last) check = 0;    /* entered by the decode of the last frame: no later frame tests it */
        } else if (!left) {
            break;
        }
    }
    v->nax = nax; v->decw = decw; v->decr = decr; v->sp = sp; v->lsa = lsa; v->env = env;
    k->endx |= endx;
}

/* n frames of one voice. render: also produce samples into acc (dry/wet per frame, gated by the core's VMIX masks). Returns the
 * number of frames in which the voice was active (phase > STOP at the render point). */
static uint32_t run_voice(int c, int vi, int n, int render, int32_t (*acc)[BLK])
{
    core_t *k = &g_core[c];
    voice_t *v = &k->v[vi];
    uint32_t nax = v->nax, decw = v->decw, decr = v->decr, sp = v->sp, lsa = v->lsa, ctr = v->env_counter, endx = 0, active = 0;
    uint32_t ia0 = g_ia[0], ia1 = g_ia[1];
    int32_t env = v->env;
    int phase = v->phase, f, flags = v->flags, lsa_manual = v->lsa_manual;
    const uint32_t pitch = v->pitch > 0x3FFF ? 0x3FFF : v->pitch;
    const int sweep = ((v->vol[0].reg | v->vol[1].reg) & 0x8000) != 0;
    const int m0 = (k->vmix[0] >> vi) & 1, m1 = (k->vmix[1] >> vi) & 1, m2 = (k->vmix[2] >> vi) & 1, m3 = (k->vmix[3] >> vi) & 1;
    int32_t vl = v->vol[0].value, vr = v->vol[1].value;
    const uint8_t *ram = g_ram;

    if (phase == PH_STOP && !sweep && (nax & 7) != 0) { run_stopped(k, v, vi, n, pitch); return 0; }
    for (f = 0; f < n; f++) {
        uint32_t blkw = nax & 0xFFFF8u;
        if (sweep) { vs_tick(&v->vol[0]); vs_tick(&v->vol[1]); vl = v->vol[0].value; vr = v->vol[1].value; }
        /* block header read: IRQ test, flags, loop start */
        IRQCHK(blkw);
        flags = ram[(blkw << 1) + 1];
        if ((flags & 4) && !lsa_manual) lsa = blkw;
        if ((int32_t)(decw - decr) <= 12) {            /* decode 4 samples */
            if (phase > PH_STOP && render) {
                int i, base;
                if (!v->sbuf_ok) {
                    int h1 = v->prev1, h2 = v->prev2;
                    spu2_adpcm_decode_block(ram + (blkw << 1), &h1, &h2, v->sbuf);
                    v->prev1 = h1; v->prev2 = h2;
                    v->sbuf_ok = 1;
                }
                base = ((int)(nax & 7) - 1) * 4;
                for (i = 0; i < 4; i++) v->fifo[(decw + i) & 31] = v->sbuf[base + i];
            }
            decw += 4;
            IRQCHK(nax); nax = (nax + 1) & WMASK;
            if ((nax & 7) == 0) {
                if (flags & 1) {
                    endx |= 1u << vi;
                    nax = lsa;
                    if (!(flags & 2)) { env = 0; phase = PH_STOP; }
                }
                IRQCHK(nax); nax = (nax + 1) & WMASK;
                v->sbuf_ok = 0;
            }
        }
        if (phase > PH_STOP) {
            active++;
            if (!render) {      /* envelope bookkeeping only (ENVX, phase stay exact) */
                if (!adsr_step(v->ph, &phase, &ctr, &env)) { env = 0; phase = PH_STOP; }
            } else {
                const int16_t *t = &g_gauss[((sp & 0x0FF0) >> 4) * 4];
                int32_t val, l, r;
                val  = (t[0] * v->fifo[(decr + 0) & 31]) >> 15;
                val += (t[1] * v->fifo[(decr + 1) & 31]) >> 15;
                val += (t[2] * v->fifo[(decr + 2) & 31]) >> 15;
                val += (t[3] * v->fifo[(decr + 3) & 31]) >> 15;
                if (!adsr_step(v->ph, &phase, &ctr, &env)) { env = 0; phase = PH_STOP; }
                val = apply(val, env);
                v->outx = val;
                l = apply(val, vl);
                r = apply(val, vr);
                if (m0) acc[0][f] += l;
                if (m1) acc[1][f] += r;
                if (m2) acc[2][f] += l;
                if (m3) acc[3][f] += r;
            }
        }
        sp += pitch;
        decr += sp >> 12;
        sp &= 0xFFF;
    }
    v->nax = nax; v->decw = decw; v->decr = decr; v->sp = sp; v->lsa = lsa; v->env_counter = ctr; v->env = env;
    v->phase = phase; v->flags = (uint8_t)flags;
    k->endx |= endx;
    return active;
}

static void mix_block(int16_t *out, int n, int render)
{
    int c, i, f, sweep[2];
    for (c = 0; c < 2; c++) {
        int32_t (*acc)[BLK] = g_acc[c];
        if (render) memset(acc, 0, sizeof g_acc[c]);
        for (i = 0; i < NV; i++) g_stats.voices_active_sum += run_voice(c, i, n, render, acc);
    }
    if (!render) {
        for (c = 0; c < 2; c++)
            if ((g_core[c].mvol[0].reg | g_core[c].mvol[1].reg) & 0x8000)
                for (f = 0; f < n; f++) { vs_tick(&g_core[c].mvol[0]); vs_tick(&g_core[c].mvol[1]); }
        memset(out, 0, (size_t)n * 4);
        return;
    }
    sweep[0] = ((g_core[0].mvol[0].reg | g_core[0].mvol[1].reg) & 0x8000) != 0;   /* vs_tick is a no-op without it; regs change only between calls */
    sweep[1] = ((g_core[1].mvol[0].reg | g_core[1].mvol[1].reg) & 0x8000) != 0;
    for (f = 0; f < n; f++) {
        int32_t o[2][2], ext[2];
        for (c = 0; c < 2; c++) {
            core_t *k = &g_core[c];
            int32_t dry[2], wet[2], td[2], tw[2], rv[2] = { 0, 0 };
            uint32_t m = k->mmix;
            dry[0] = g_acc[c][0][f]; dry[1] = g_acc[c][1][f]; wet[0] = g_acc[c][2][f]; wet[1] = g_acc[c][3][f];
            if (sweep[c]) { vs_tick(&k->mvol[0]); vs_tick(&k->mvol[1]); }
            dry[0] = clamp16(dry[0]); dry[1] = clamp16(dry[1]); wet[0] = clamp16(wet[0]); wet[1] = clamp16(wet[1]);
            if (c == 1) {
                ext[0] = apply(clamp16(o[0][0]), g_core[0].mvol[0].value);
                ext[1] = apply(clamp16(o[0][1]), g_core[0].mvol[1].value);
                ext[0] = apply(ext[0], g_core[1].avol[0]);
                ext[1] = apply(ext[1], g_core[1].avol[1]);
            } else {
                ext[0] = ext[1] = 0;
            }
            td[0] = (m & 0x800 ? dry[0] : 0) + (m & 0x008 ? ext[0] : 0);
            td[1] = (m & 0x400 ? dry[1] : 0) + (m & 0x004 ? ext[1] : 0);
            tw[0] = (m & 0x200 ? wet[0] : 0) + (m & 0x002 ? ext[0] : 0);
            tw[1] = (m & 0x100 ? wet[1] : 0) + (m & 0x001 ? ext[1] : 0);
            if (g_reverb && k->fx_on) g_reverb(c, tw[0], tw[1], &rv[0], &rv[1]);
            o[c][0] = td[0] + apply(rv[0], k->evol[0]);
            o[c][1] = td[1] + apply(rv[1], k->evol[1]);
        }
        for (i = 0; i < 2; i++) {
            int32_t s = apply(clamp16(o[1][i]), g_core[1].mvol[i].value), a = s < 0 ? -s : s;
            if (a > g_stats.peak) g_stats.peak = a;
            out[2 * f + i] = (int16_t)s;
        }
    }
}

void spu2_mix(int16_t *out, uint32_t frames)
{
    uint32_t left = frames;
    int c, i;
    if (!frames) return;
    /* latched KOFF then KON, applied before the first frame (they are cleared there, so later frames see none) */
    for (c = 0; c < 2; c++) {
        core_t *k = &g_core[c];
        for (i = 0; i < NV; i++) {
            if ((k->koff >> i) & 1) { voice_t *v = &k->v[i]; if (v->phase != PH_STOP) { v->phase = PH_RELEASE; v->env_counter = 0; } }
        }
        k->koff = 0;
        if (k->kon) {
            k->endx &= ~k->kon;
            for (i = 0; i < NV; i++) if ((k->kon >> i) & 1) voice_start(c, i);
            k->kon = 0;
        }
    }
    irq_arm();
    while (left) {
        int n = left > BLK ? BLK : (int)left;
        mix_block(out + 2 * (frames - left), n, g_render);
        left -= (uint32_t)n;
    }
    g_stats.frames += frames;
}
