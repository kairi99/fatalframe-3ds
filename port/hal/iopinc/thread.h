#ifndef PORT_IOP_THREAD_H
#define PORT_IOP_THREAD_H
struct ThreadParam { unsigned int attr; unsigned int option; int (*entry)(); unsigned int stackSize; unsigned int initPriority; };
int CreateThread(struct ThreadParam *param);
int StartThread(int thid, unsigned long arg);
int SleepThread(void);
int iWakeupThread(int thid);
int GetThreadId(void);
#endif
