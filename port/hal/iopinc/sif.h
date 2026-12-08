#ifndef PORT_IOP_SIF_H
#define PORT_IOP_SIF_H
typedef struct { unsigned int data, addr, size, mode; } sceSifDmaData;
int sceSifDmaStat(unsigned int id);
unsigned int sceSifSetDma(sceSifDmaData *sdd, int len);
#endif
