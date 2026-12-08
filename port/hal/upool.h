/* Task 6.82: a dedicated arena for the gfx upload buffers (reference copies, deferred copies, alias copies, shadows: 8 KiB and more, 250-500 KB typically). They live and die in a
 * pattern of their own; in the console's malloc heap they left only small holes between the long-lived blocks (p11: 7 MiB free, largest block 61-216 KiB, 64-256 KB asks failed). */
#ifndef UPOOL_H
#define UPOOL_H
#include <stddef.h>
#include <stdint.h>
/* task 6.84: the arena is a struct so that a second one can exist (3DS: the mesh arena in linear memory, bk_c3d.c) */
typedef struct { unsigned char *ap; uint32_t asz, live, peak, nfall, minfree, gran; volatile int lk; } UpPool;
void  up_pool_attach(UpPool *p, void *base, uint32_t size, uint32_t gran);   /* base aligned to gran (a power of 2, 16 or more); every block and payload is gran aligned */
void *upp_alloc(UpPool *p, size_t n);    /* 0 when it does not fit (no malloc fallback) */
int   upp_free(UpPool *p, void *q);      /* 1 = it was the pool's pointer and is back, 0 = not ours */
void  upp_state(UpPool *p, unsigned *v);
void *up_big_alloc(size_t n);          /* from the arena (best fit); malloc when it is full or n is small */
void  up_big_free(void *p);            /* arena pointer: back to the arena (coalesced); anything else: free */
void  up_pool_init(void);              /* once, early (port_ee_alloc), before the heap churns */
void  up_pool_state(unsigned *v);      /* KiB: arena size, live, peak live, largest free block; v[4] = allocations that fell back to malloc */
#endif
