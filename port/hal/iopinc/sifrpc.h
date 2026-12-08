#ifndef PORT_IOP_SIFRPC_H
#define PORT_IOP_SIFRPC_H
/* the RPC server thread (IopMainLoop) is not run in the port: sif.c calls the dispatcher directly */
typedef struct { int dummy[16]; } sceSifQueueData;
typedef struct { int dummy[16]; } sceSifServeData;
void sceSifInitRpc(unsigned int mode);
void sceSifSetRpcQueue(sceSifQueueData *q, int thid);
void sceSifRegisterRpc(sceSifServeData *sd, unsigned int id, void *(*func)(unsigned int, void *, int), void *buf, void *cfunc, void *cbuf, sceSifQueueData *q);
void sceSifRpcLoop(sceSifQueueData *q);
#endif
