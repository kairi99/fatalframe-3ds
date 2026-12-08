/* Internal glue between sound_iop.c (callbacks, DMA completion) and sound_libsd.c (libsd over spu2). Task 5.1. */
#ifndef PORT_SOUND_LIBSD_H
#define PORT_SOUND_LIBSD_H
typedef int (*sd_trans_cb)(int ch, void *data);
typedef void (*sd_irq_cb)(int core_bits, void *data);
void sd_trans_start(int ch);
int sd_trans_pending(int ch);
void sd_trans_set(int ch, sd_trans_cb fn, void *data);
void sd_trans_complete(int ch);
void sd_irq_set(sd_irq_cb fn, void *data);
#endif
