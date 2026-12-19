/* kernel_core.h — shared dense numeric cores for the two kernel families.
 *
 * `linalg_*` (linalg.c) works on flat [f64] lists with explicit dims and
 * `kernels_*` (kernels.c, the std:nn / kernel_ops surface) works on nested
 * [[f64]] lists. Both used to carry their own copy of every loop: dot,
 * matvec, matmul, softmax and attention existed twice, with the same
 * arithmetic written out separately. The arithmetic lives here once, over
 * raw doubles; the two adapters keep their own argument checking,
 * list<->double conversion and diagnostics, so each public surface behaves
 * exactly as before.
 *
 * Every core below fixes each output element's accumulation sequence, so the
 * parallel paths are bit-identical to the serial ones (only independent
 * outputs are split across workers) and a caller can pick a path on cost
 * alone without changing a result.
 */
#ifndef ASTRA_KERNEL_CORE_H
#define ASTRA_KERNEL_CORE_H

#include <stdint.h>

/* sum_i a[i]*b[i] over the shared prefix, 4-way fma accumulation. */
double a_kcore_dot(const double *a, const double *b, uint64_t m);

/* out[j] = bias[j] + sum_i x[i]*w[i*nout + j]; `bias` may be NULL (zeros),
 * `w` is [nin][nout] row-major. */
void a_kcore_matvec(double *out, const double *x, const double *w,
                    const double *bias, int64_t nin, int64_t nout);

/* out = a @ b with a [m][k] and b [k][cols] row-major, cache-tiled ikj.
 * `out` is zero-filled by the call. */
void a_kcore_matmul(double *out, const double *a, const double *b,
                    int64_t m, int64_t k, int64_t cols);

/* Batched matmul, equal contiguous batches: out[(bb*m+i)*cols + j] =
 * sum_t a[(bb*m+i)*k + t] * b[(bb*k + t)*cols + j]. */
void a_kcore_matmul_batched(double *out, const double *a, const double *b,
                            int64_t nbatch, int64_t m, int64_t k, int64_t cols);

/* scores[r] = dot(q, k[r]) / sqrt(dk) for k [nk][dk] row-major. */
void a_kcore_attention_scores(double *scores, const double *q, const double *k,
                              int64_t nk, int64_t dk);

/* Single-query scaled dot-product attention, fused:
 * out[c] = sum_r softmax_r(dot(q,k[r])/sqrt(dk)) * v[r][c]. */
void a_kcore_attention(double *out, const double *q, const double *k,
                       const double *v, int64_t nk, int64_t dk, int64_t dv);

/* Numerically stable softmax over `len` (> 0) values, written to `out`. */
void a_kcore_softmax(double *out, const double *x, uint64_t len);

/* Binary32 twins of the two GEMM-shaped cores above, for fp32 storage. They
 * run the identical tiled ikj order and per-output-element accumulation
 * sequence, with float loads and float fma; only the element type differs,
 * so an fp32 caller gets the same bits as the serial fp32 loop. */
void a_kcore_matmul_f32(float *out, const float *a, const float *b,
                        int64_t m, int64_t k, int64_t cols);

/* out = a @ b^T with a [m][k] and b [cols][k] row-major: the layout a
 * transposed right operand already has, so Q@K^T never materializes the
 * transpose. Same per-output ascending-t accumulation as a_kcore_matmul. */
void a_kcore_matmul_nt(double *out, const double *a, const double *b,
                       int64_t m, int64_t k, int64_t cols);

/* Max and total stay in double so a single-precision accumulator cannot
 * degrade the probabilities; only the loads, the fill and the result are
 * binary32. */
void a_kcore_softmax_f32(float *out, const float *x, uint64_t len);

/* Binary32 twin of a_kcore_matmul_nt. */
void a_kcore_matmul_nt_f32(float *out, const float *a, const float *b,
                           int64_t m, int64_t k, int64_t cols);

#endif /* ASTRA_KERNEL_CORE_H */
