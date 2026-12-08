/* libsd (IOP side) over the SPU2 model. Task 5.1. Implements exactly the calls IOPSYS.IRX makes (see docs/phase5/5.1-audio.md
 * section 2): sceSdInit, SetParam/GetParam, SetSwitch/GetSwitch, SetAddr, SetCoreAttr, SetEffectAttr, VoiceTrans,
 * VoiceTransStatus, SetSpu2IntrHandler, SetTransIntrHandler. Entry-word layout is documented in iopinc/libsd.h (the
 * constants below must match it). Semantics are the documented libsd behaviour; not checked against LIBSD.IRX code. */
#include <string.h>

#include "hal.h"
#include "spu2.h"
#include "sound_libsd.h"

#define VP_VOLL 0x00
#define VP_PITCH 0x02
#define S_KON 0x15
#define S_KOFF 0x16
#define S_ENDX 0x17
#define S_VMIXL 0x18
#define S_VMIXEL 0x19
#define S_VMIXR 0x1a
#define S_VMIXER 0x1b
#define S_PMON 0x13
#define S_NON 0x14
#define VA_SSA 0x1c
#define VA_LSAX 0x1d
#define VA_NAX 0x1e

static int g_effect_mode[2];

int sceSdInit(int flag)
{
    /* COLD resets the whole SPU2; HOT (IAdpcmInit calls it after ISeInit configured core 1) keeps register state and
     * sound RAM in this model (assumption: libsd's hot init only re-arms its own bookkeeping). */
    if (flag == 0) spu2_init();
    return 0;
}

int sceSdSetParam(unsigned short entry, unsigned short value)
{
    int core = entry & 1, p = entry >> 8;
    if (entry & 0x80) {
        switch (p) {
        case 0x09: spu2_core_write(core, SPU2_MVOLL, value); break;
        case 0x0a: spu2_core_write(core, SPU2_MVOLR, value); break;
        case 0x0b: spu2_core_write(core, SPU2_EVOLL, value); break;
        case 0x0c: spu2_core_write(core, SPU2_EVOLR, value); break;
        case 0x0d: spu2_core_write(core, SPU2_AVOLL, value); break;
        case 0x0e: spu2_core_write(core, SPU2_AVOLR, value); break;
        case 0x0f: spu2_core_write(core, SPU2_BVOLL, value); break;
        case 0x10: spu2_core_write(core, SPU2_BVOLR, value); break;
        default: HAL_UNIMPL(); break;
        }
    } else if (p >= VP_VOLL && p <= 0x04) {
        spu2_voice_write(core, (entry >> 1) & 0x3f, p, value);
    } else {
        HAL_UNIMPL();
    }
    return 0;
}

unsigned short sceSdGetParam(unsigned short entry)
{
    int core = entry & 1, p = entry >> 8;
    if (!(entry & 0x80) && p >= 0 && p <= 0x07) return spu2_voice_read(core, (entry >> 1) & 0x3f, p);
    HAL_UNIMPL();
    return 0;
}

void sceSdSetSwitch(unsigned short entry, unsigned int value)
{
    int core = entry & 1;
    switch (entry >> 8) {
    case S_KON: spu2_kon(core, value & 0xffffffu); break;
    case S_KOFF: spu2_koff(core, value & 0xffffffu); break;
    case S_ENDX: spu2_endx_clear(core, 0xffffffu); break; /* the module only writes 0 = clear */
    case S_VMIXL: spu2_mask_set(core, SPU2_M_VMIXL, value); break;
    case S_VMIXR: spu2_mask_set(core, SPU2_M_VMIXR, value); break;
    case S_VMIXEL: spu2_mask_set(core, SPU2_M_VMIXEL, value); break;
    case S_VMIXER: spu2_mask_set(core, SPU2_M_VMIXER, value); break;
    case S_PMON: spu2_mask_set(core, SPU2_M_PMON, value); break;
    case S_NON: spu2_mask_set(core, SPU2_M_NON, value); break;
    default: HAL_UNIMPL(); break;
    }
}

unsigned int sceSdGetSwitch(unsigned short entry)
{
    int core = entry & 1;
    switch (entry >> 8) {
    case S_ENDX: return spu2_endx(core);
    case S_VMIXL: return spu2_mask_get(core, SPU2_M_VMIXL);
    case S_VMIXR: return spu2_mask_get(core, SPU2_M_VMIXR);
    case S_VMIXEL: return spu2_mask_get(core, SPU2_M_VMIXEL);
    case S_VMIXER: return spu2_mask_get(core, SPU2_M_VMIXER);
    default: HAL_UNIMPL(); return 0;
    }
}

void sceSdSetAddr(unsigned short entry, unsigned int value)
{
    int core = entry & 1, p = entry >> 8;
    if (entry & 0x80) {
        switch (p) {
        case 0x20: spu2_irq_addr(core, value); break; /* SD_A_IRQA */
        case 0x1f: break;                              /* SD_A_TSA: transfers carry their own address */
        case 0x21: break;                              /* SD_A_EEA: reverb work area end, no reverb */
        default: HAL_UNIMPL(); break;
        }
    } else if (p == VA_SSA) {
        spu2_voice_set_ssa(core, (entry >> 1) & 0x3f, value);
    } else {
        HAL_UNIMPL();
    }
}

unsigned int sceSdGetAddr(unsigned short entry)
{
    if (!(entry & 0x80) && (entry >> 8) == VA_NAX) return spu2_voice_get_nax(entry & 1, (entry >> 1) & 0x3f);
    HAL_UNIMPL();
    return 0;
}

void sceSdSetCoreAttr(unsigned short entry, unsigned short value)
{
    int core = entry & 1;
    switch (entry & 0xfe) {
    case 2: spu2_effect_enable(core, value != 0); break;
    case 4: spu2_irq_enable(core, value != 0); break;
    case 6: spu2_mute(core, value != 0); break;
    default: HAL_UNIMPL(); break;
    }
}

/* Reverb is not implemented: record the requested type (the game asks for studio B, depth 0x1FFF, clear work area). */
typedef struct { int core; int mode; short depth_L; short depth_R; int delay; int feedback; } fx_attr_t;
int sceSdSetEffectAttr(int core, void *attr)
{
    fx_attr_t *a = attr;
    g_effect_mode[core & 1] = a->mode;
    hal_snd_log("sound: sceSdSetEffectAttr core %d mode 0x%x depth %d/%d delay %d feedback %d (reverb not implemented)\n",
             core, a->mode, a->depth_L, a->depth_R, a->delay, a->feedback);
    return 0;
}

unsigned int sceSdVoiceTrans(short channel, unsigned short mode, unsigned char *iopaddr, unsigned char *spuaddr, unsigned int size)
{
    int ch = channel & 1;
    if (sd_trans_pending(ch)) sd_trans_complete(ch); /* previous transfer finishes first (the real call would return busy) */
    if (hal_audio_log_on() && !(size == 0x800 && ch == 0 && 0))
        plat_log("audio-dma: tick %u core %d mode %d spu 0x%06x iop %p size 0x%x\n", hal_vblank_count(), ch, mode & 3,
                 (unsigned)(uintptr_t)spuaddr, (void *)iopaddr, size);
    if ((mode & 3) == 0) spu2_dma_write(ch, (uint32_t)(uintptr_t)spuaddr, iopaddr, size);
    else if ((mode & 3) == 1) spu2_dma_read(ch, (uint32_t)(uintptr_t)spuaddr, iopaddr, size);
    else HAL_UNIMPL();
    sd_trans_start(ch);
    return size;
}

/* flag 0 = wait for completion (and run its callback), 1 = poll. Returns 1 when no transfer is outstanding. */
int sceSdVoiceTransStatus(short channel, short flag)
{
    int ch = channel & 1;
    if (flag == 0) { sd_trans_complete(ch); return 1; }
    return sd_trans_pending(ch) ? 0 : 1;
}

void *sceSdSetSpu2IntrHandler(void *fn, void *data)
{
    sd_irq_set((sd_irq_cb)fn, data);
    return NULL;
}

void *sceSdSetTransIntrHandler(int channel, void *fn, void *data)
{
    sd_trans_set(channel, (sd_trans_cb)fn, data);
    return NULL;
}
