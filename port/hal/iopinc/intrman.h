#ifndef PORT_IOP_INTRMAN_H
#define PORT_IOP_INTRMAN_H
int CpuEnableIntr(void);
int EnableIntr(int n);
int CpuSuspendIntr(int *state);
int CpuResumeIntr(int state);
#endif
