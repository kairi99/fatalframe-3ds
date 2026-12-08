/* IOP-side libsd API as used by IOPSYS.IRX, implemented over the SPU2 model (sound_libsd.c). Task 5.1.
 * Entry-word encoding is this port's own (the shipped libsd's numbers are not needed: the module only uses the
 * names), except where the module uses literals: SD_VP_PITCH == 0x200, SD_C_IRQ_ENABLE == 4 (checked in the
 * shipped binary: AdpcmSpu2IntrHander ORs 4 into the core number), SD_C_EFFECT_ENABLE == 2 (ISeInit: SetCoreAttr(3, 1)). */
#ifndef PORT_IOP_LIBSD_H
#define PORT_IOP_LIBSD_H
#include "sdmacro.h"
#define SD_CORE_0 0
#define SD_CORE_1 1
#define SD_VOICE(n) ((n) << 1)

#define SD_VP_VOLL  (0x00 << 8)
#define SD_VP_VOLR  (0x01 << 8)
#define SD_VP_PITCH (0x02 << 8)
#define SD_VP_ADSR1 (0x03 << 8)
#define SD_VP_ADSR2 (0x04 << 8)
#define SD_VP_ENVX  (0x05 << 8)
#define SD_P_EVOLL  ((0x0b << 8) + (0x01 << 7))
#define SD_P_EVOLR  ((0x0c << 8) + (0x01 << 7))

#define SD_S_PMON   (0x13 << 8)
#define SD_S_NON    (0x14 << 8)
#define SD_S_KON    (0x15 << 8)
#define SD_S_KOFF   (0x16 << 8)
#define SD_S_ENDX   (0x17 << 8)
#define SD_S_VMIXL  (0x18 << 8)
#define SD_S_VMIXEL (0x19 << 8)
#define SD_S_VMIXR  (0x1a << 8)
#define SD_S_VMIXER (0x1b << 8)

#define SD_VA_SSA   (0x1c << 8)
#define SD_VA_LSAX  (0x1d << 8)
#define SD_VA_NAX   (0x1e << 8)
#define SD_A_TSA    ((0x1f << 8) + (1 << 7))
#define SD_A_IRQA   ((0x20 << 8) + (1 << 7))
#define SD_A_EEA    ((0x21 << 8) + (1 << 7))

#define SD_C_EFFECT_ENABLE 2
#define SD_C_IRQ_ENABLE    4
#define SD_C_MUTE_ENABLE   6

#define SD_INIT_HOT 1
#define SD_TRANS_STATUS_WAIT  0
#define SD_TRANS_STATUS_CHECK 1

#define SD_REV_MODE_OFF      0
#define SD_REV_MODE_STUDIO_B 3
#define SD_REV_MODE_CLEAR_WA (1 << 8)

typedef struct { int core; int mode; short depth_L; short depth_R; int delay; int feedback; } sceSdEffectAttr;
typedef void (*sceSdSpu2IntrHandler)(int, void *);
typedef int (*sceSdTransIntrHandler)(int, void *);

int sceSdInit(int flag);
int sceSdSetParam(unsigned short entry, unsigned short value);
unsigned short sceSdGetParam(unsigned short entry);
void sceSdSetSwitch(unsigned short entry, unsigned int value);
unsigned int sceSdGetSwitch(unsigned short entry);
void sceSdSetAddr(unsigned short entry, unsigned int value);
unsigned int sceSdGetAddr(unsigned short entry);
void sceSdSetCoreAttr(unsigned short entry, unsigned short value);
int sceSdSetEffectAttr(int core, sceSdEffectAttr *attr);
unsigned int sceSdVoiceTrans(short channel, unsigned short mode, unsigned char *iopaddr, unsigned char *spuaddr, unsigned int size);
int sceSdVoiceTransStatus(short channel, short flag);
sceSdSpu2IntrHandler sceSdSetSpu2IntrHandler(sceSdSpu2IntrHandler func, void *data);
sceSdTransIntrHandler sceSdSetTransIntrHandler(int channel, sceSdTransIntrHandler func, void *data);
#endif
