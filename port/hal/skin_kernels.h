/* Task 7.23: study kernels, see skin_kernels.c. prim[2i], prim[2i+1] = the two source records of vertex i (32 bytes each, 16-byte aligned),
 * mat[2i], mat[2i+1] = the two bone matrices (16 floats each), dp = 8 floats per vertex. */
#ifndef PORT_HAL_SKIN_KERNELS_H
#define PORT_HAL_SKIN_KERNELS_H
#ifdef __cplusplus
extern "C" {
#endif
int sk_guard(const unsigned int *w, unsigned int n);
unsigned int sk_c_run(float *dp, float *const *prim, float *const *mat, unsigned int n, int guard);
unsigned int sk_guard_run(float *const *prim, float *const *mat, unsigned int n);
void sk_touch_run(float *dp, float *const *prim, unsigned int n);
void sk_k0_run(float *dp, float *const *prim, float *const *mat, unsigned int n);   /* needs SKB_GAME */
void sk_vfp_run(float *dp, float *const *prim, float *const *mat, unsigned int n);  /* ARM only; no guard */
void skin_bench(void);                                                              /* skin_bench.c, key skbench */
#ifdef __cplusplus
}
#endif
#endif
