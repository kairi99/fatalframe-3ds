#ifndef PORT_IOP_LIBCDVD_H
#define PORT_IOP_LIBCDVD_H
/* IOP-side libcdvd as seen by iopcdvd.c; layouts equal the EE-side HAL's (Himuro/include/sce/libcdvd.h) */
typedef struct { unsigned char trycount, spindlctrl, datapattern, pad; } sceCdRMode;
typedef struct { unsigned int lsn, size; char name[16]; unsigned char date[8]; unsigned int flag; } sceCdlFILE;
int sceCdSearchFile(sceCdlFILE *fp, const char *name);
int sceCdDiskReady(int mode);
int sceCdRead(unsigned int lsn, unsigned int sectors, void *buf, sceCdRMode *mode);
int sceCdSync(int mode);
int sceCdBreak(void);
int sceCdGetError(void);
#endif
