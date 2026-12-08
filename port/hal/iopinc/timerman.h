#ifndef PORT_IOP_TIMERMAN_H
#define PORT_IOP_TIMERMAN_H
struct SysClock { unsigned int low; unsigned int hi; };
void USec2SysClock(unsigned int usec, struct SysClock *clock);
int AllocHardTimer(int source, int size, int prescale);
int SetTimerHandler(int timid, unsigned long compare, unsigned int (*handler)(void *), void *common);
int SetupHardTimer(int timid, int source, int mode, int prescale);
int StartHardTimer(int timid);
#endif
