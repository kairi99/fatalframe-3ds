#ifndef PORT_IOP_SYSMEM_H
#define PORT_IOP_SYSMEM_H
void *AllocSysMemory(int mode, int size, void *ptr);
int QueryMemSize(void);
int QueryTotalFreeMemSize(void);
int QueryMaxFreeMemSize(void);
void FlushDcache(void);
#endif
