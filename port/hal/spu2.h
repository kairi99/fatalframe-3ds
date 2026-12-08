/* SPU2 software model (task 5.1). Two cores x 24 voices, 2 MiB sound RAM, integer only, deterministic.
 * Register-level API used by the libsd layer (sound_libsd.c). Hardware semantics follow PCSX2's
 * pcsx2/SPU2/ (read for behaviour, nothing copied); see the header of spu2.c for what is modelled.
 * Layering: HAL only; no platform calls. Rendering is pull based: spu2_mix() produces 48 kHz stereo. */
#ifndef PORT_SPU2_H
#define PORT_SPU2_H

#include <stdint.h>

#define SPU2_RAM_SIZE   0x200000u
#define SPU2_NVOICES    24
#define SPU2_RATE       48000

/* voice register indices (16-bit registers, same meaning as the hardware registers) */
enum {
    SPU2_VOLL = 0, SPU2_VOLR, SPU2_PITCH, SPU2_ADSR1, SPU2_ADSR2,
    SPU2_ENVX,   /* read only: current envelope level (15 bit) */
    SPU2_VOLXL,  /* read only: current volume (sweep state) */
    SPU2_VOLXR
};
/* core register indices */
enum {
    SPU2_MVOLL = 0, SPU2_MVOLR, SPU2_EVOLL, SPU2_EVOLR, SPU2_AVOLL, SPU2_AVOLR, SPU2_BVOLL, SPU2_BVOLR
};
/* voice bit masks (24 bits each) */
enum { SPU2_M_VMIXL = 0, SPU2_M_VMIXR, SPU2_M_VMIXEL, SPU2_M_VMIXER, SPU2_M_MMIX /* 16-bit */, SPU2_M_NON, SPU2_M_PMON };

void     spu2_init(void);                         /* power-on state (also what sceSdInit(COLD) restores) */
uint8_t *spu2_ram(void);                          /* 2 MiB; direct access, no IRQ checks */

void     spu2_voice_write(int core, int voice, int reg, uint16_t v);
uint16_t spu2_voice_read (int core, int voice, int reg);
void     spu2_voice_set_ssa(int core, int voice, uint32_t byte_addr);  /* start address, 16-byte aligned effectively */
void     spu2_voice_set_lsa(int core, int voice, uint32_t byte_addr);  /* loop start; stops start-flag updates until next key-on */
uint32_t spu2_voice_get_nax(int core, int voice);                      /* current block address (bytes) */

void     spu2_core_write(int core, int reg, uint16_t v);
void     spu2_mask_set(int core, int which, uint32_t mask);
uint32_t spu2_mask_get(int core, int which);
void     spu2_kon (int core, uint32_t mask);
void     spu2_koff(int core, uint32_t mask);
uint32_t spu2_endx(int core);
void     spu2_endx_clear(int core, uint32_t mask);   /* clear the given voice bits (libsd writes ENDX = 0 to clear all) */

/* core attribute bits (hardware ATTR register semantics, not the libsd entry numbers) */
void     spu2_effect_enable(int core, int on);
void     spu2_irq_enable(int core, int on);          /* disabling also clears the IRQ status */
void     spu2_irq_addr(int core, uint32_t byte_addr);
void     spu2_mute(int core, int on);
/* IRQ: raised when an enabled core fetches an ADPCM block at the IRQ address (voice read) or a DMA write touches it.
 * Returns bit0 = core 0, bit1 = core 1 raised since the last call; clears that record. */
uint32_t spu2_irq_take(void);

/* sound RAM transfers (what sceSdVoiceTrans / BlockTrans do): write with IRQ-address check */
void     spu2_dma_write(int core, uint32_t byte_addr, const void *src, uint32_t bytes);
void     spu2_dma_read (int core, uint32_t byte_addr, void *dst, uint32_t bytes);

/* Render `frames` stereo frames (interleaved L,R int16) at 48 kHz. Final output = what reaches the DAC. */
void     spu2_mix(int16_t *out, uint32_t frames);
/* 0 = bookkeeping only (benchmark): same key-on/off, envelope, NAX, ENDX, IRQ behaviour, but no sample generation; output is zeros. */
void     spu2_set_render(int on);

/* Reverb hook (reverb itself is NOT implemented). Called once per rendered frame per core with the wet-bus
 * input (sum of voices with VMIXEL/ER, scaled as on hardware) when the core has effects enabled; the hook returns
 * the effect output which is added to the core output after EVOL. NULL (default) = wet bus is dropped. */
typedef void (*spu2_reverb_fn)(int core, int32_t in_l, int32_t in_r, int32_t *out_l, int32_t *out_r);
void     spu2_set_reverb_hook(spu2_reverb_fn fn);

/* Instrumentation for verification and the audio report (no effect on output). */
typedef struct {
    uint32_t kon_count[2];        /* key-on events per core */
    uint32_t voices_active_sum;   /* sum over rendered frames of active voices (both cores) */
    uint32_t frames;
    int32_t  peak;                /* max |sample| of the last spu2_mix call chain since reset */
    uint32_t clipped;             /* samples that hit the int16 limit */
} spu2_stats_t;
const spu2_stats_t *spu2_stats(void);
void     spu2_stats_reset(void);
typedef void (*spu2_kon_trace_fn)(int core, int voice, uint32_t ssa, uint16_t pitch, uint16_t voll, uint16_t volr,
                                  uint16_t adsr1, uint16_t adsr2);
void     spu2_set_kon_trace(spu2_kon_trace_fn fn);   /* called at every key-on of a voice */

/* Test access to the numeric building blocks (verified in port/tests/sound/). */
const int16_t *spu2_gauss_table(void);                                   /* 256 phases x 4 taps = 1024 entries */
int      spu2_adpcm_decode_block(const uint8_t *blk16, int *hist1, int *hist2, int16_t out28[28]);  /* returns flags byte */
#endif
