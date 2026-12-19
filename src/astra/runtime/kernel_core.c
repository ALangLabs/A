/* kernel_core.c — one implementation of the dense numeric loops shared by
 * the `linalg_*` and `kernels_*` builtin families. See kernel_core.h.
 *
 * Parallelism: only independent output elements are split across the pool
 * (matmul rows, matvec columns, attention score rows, softmax's elementwise
 * exp fill). Reductions — the k accumulation of one output element, the
 * softmax total, the attention value mix — stay serial so the FP ordering,
 * and therefore every result bit, is the same as the serial loop. Work below
 * ~1M multiply-adds stays serial: dispatch costs more than it saves.
 */
#include "kernel_core.h"

#include "a_runtime_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Tile width for the blocked matmul loops (Mojo/CBLAS-style cache blocking:
 * a 32-wide tile of doubles is 256 bytes, so an output row segment and the
 * 32 B-rows it touches stay hot in L1 while the k loop streams). */
#define KC_TILE 32
#define KC_PAR_MIN ((int64_t)1 << 20)

static int kc_par_ok(double work) {
    return work >= (double)KC_PAR_MIN && a_par_workers() > 1;
}

double a_kcore_dot(const double *a, const double *b, uint64_t m) {
    double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
    uint64_t i = 0;
    for (; i + 4 <= m; i += 4) {
        acc0 = fma(a[i], b[i], acc0);
        acc1 = fma(a[i + 1], b[i + 1], acc1);
        acc2 = fma(a[i + 2], b[i + 2], acc2);
        acc3 = fma(a[i + 3], b[i + 3], acc3);
    }
    for (; i < m; i++) acc0 = fma(a[i], b[i], acc0);
    return (acc0 + acc1) + (acc2 + acc3);
}

/* ------------------------------------------------------------------ */
/* matvec                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    const double *x, *w, *bias;
    double *out;
    int64_t nin, nout;
} KcMatvecCtx;

/* Column-band worker: out[j] for j in [lo,hi) accumulates x[i]*w[i,j] with i
 * ascending — the identical per-element sequence the serial loop runs. */
static void kc_matvec_cols(void *vctx, int64_t lo, int64_t hi) {
    KcMatvecCtx *c = (KcMatvecCtx *)vctx;
    int64_t nj = hi - lo;
    for (int64_t j = lo; j < hi; j++) c->out[j] = c->bias ? c->bias[j] : 0.0;
    for (int64_t i = 0; i < c->nin; i++) {
        double xi = c->x[i];
        const double *wr = c->w + (uint64_t)i * (uint64_t)c->nout + (uint64_t)lo;
        double *orow = c->out + lo;
        for (int64_t j = 0; j < nj; j++) orow[j] = fma(xi, wr[j], orow[j]);
    }
}

void a_kcore_matvec(double *out, const double *x, const double *w,
                    const double *bias, int64_t nin, int64_t nout) {
    if (bias) memcpy(out, bias, (size_t)nout * sizeof(double));
    else memset(out, 0, (size_t)nout * sizeof(double));
    if (kc_par_ok((double)nin * (double)nout)) {
        KcMatvecCtx mc = {x, w, bias, out, nin, nout};
        int64_t grain = nout / 64;
        if (grain < 1) grain = 1;
        a_par_for(nout, grain, kc_matvec_cols, &mc);
        return;
    }
    for (int64_t i = 0; i < nin; i++) {
        double xi = x[i];
        const double *wr = w + (uint64_t)i * (uint64_t)nout;
        for (int64_t j = 0; j < nout; j++) out[j] = fma(xi, wr[j], out[j]);
    }
}

/* ------------------------------------------------------------------ */
/* matmul                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const double *ad, *bd;
    double *out;
    int64_t k, cols;
} KcMatmulCtx;

/* Output is walked in KC_TILE x KC_TILE blocks: one column tile per row is
 * not enough blocking, because then every row re-streams the whole right
 * operand (a 1024-square product touches ~4 GB of b for 2 GFLOP, so the loop
 * runs on stride and latency rather than on bandwidth or FLOPs). With the row
 * block held too, a tile reads KC_TILE rows of a and KC_TILE columns of b and
 * reuses both KC_TILE times. k stays the outermost loop of the tile, so each
 * output element still accumulates ascending in k: the result is bit-identical
 * to the unblocked loop and to the serial path. */
static void kc_matmul_row(void *vctx, int64_t lo, int64_t hi) {
    KcMatmulCtx *c = (KcMatmulCtx *)vctx;
    for (int64_t ii = lo; ii < hi; ii += KC_TILE) {
        int64_t iend = ii + KC_TILE < hi ? ii + KC_TILE : hi;
        for (int64_t jj = 0; jj < c->cols; jj += KC_TILE) {
            int64_t jend = jj + KC_TILE < c->cols ? jj + KC_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                const double *brow = c->bd + (uint64_t)t * (uint64_t)c->cols;
                for (int64_t i = ii; i < iend; i++) {
                    double a = c->ad[(uint64_t)i * (uint64_t)c->k + (uint64_t)t];
                    double *orow = c->out + (uint64_t)i * (uint64_t)c->cols;
                    for (int64_t j = jj; j < jend; j++)
                        orow[j] = fma(a, brow[j], orow[j]);
                }
            }
        }
    }
}

void a_kcore_matmul(double *out, const double *a, const double *b,
                    int64_t m, int64_t k, int64_t cols) {
    memset(out, 0, (size_t)(m * cols) * sizeof(double));
    if (kc_par_ok((double)m * (double)k * (double)cols)) {
        KcMatmulCtx mc = {a, b, out, k, cols};
        a_par_for(m, 1, kc_matmul_row, &mc);
        return;
    }
    KcMatmulCtx mc = {a, b, out, k, cols};
    kc_matmul_row(&mc, 0, m);
}

typedef struct {
    const float *ad, *bd;
    float *out;
    int64_t k, cols;
} KcMatmulF32Ctx;

/* The double core's row worker with float loads and float fma: same tile
 * order, same accumulation sequence per output element. */
/* kc_matmul_row's blocking, with float loads and float fma: same tile order,
 * same per-element accumulation order. */
static void kc_matmul_f32_row(void *vctx, int64_t lo, int64_t hi) {
    KcMatmulF32Ctx *c = (KcMatmulF32Ctx *)vctx;
    for (int64_t ii = lo; ii < hi; ii += KC_TILE) {
        int64_t iend = ii + KC_TILE < hi ? ii + KC_TILE : hi;
        for (int64_t jj = 0; jj < c->cols; jj += KC_TILE) {
            int64_t jend = jj + KC_TILE < c->cols ? jj + KC_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                const float *brow = c->bd + (uint64_t)t * (uint64_t)c->cols;
                for (int64_t i = ii; i < iend; i++) {
                    float a = c->ad[(uint64_t)i * (uint64_t)c->k + (uint64_t)t];
                    float *orow = c->out + (uint64_t)i * (uint64_t)c->cols;
                    for (int64_t j = jj; j < jend; j++)
                        orow[j] = fmaf(a, brow[j], orow[j]);
                }
            }
        }
    }
}

typedef struct {
    const double *ad, *bd;
    double *out;
    int64_t k, cols;
} KcMatmulNtCtx;

/* b is [cols][k] row-major: row j of the right operand is summed with
 * ascending t exactly like the normal core, and only independent output rows
 * are split across workers, so parallel and serial agree bit for bit. */
static void kc_matmul_nt_row(void *vctx, int64_t lo, int64_t hi) {
    KcMatmulNtCtx *c = (KcMatmulNtCtx *)vctx;
    for (int64_t i = lo; i < hi; i++) {
        double *orow = c->out + (uint64_t)i * (uint64_t)c->cols;
        const double *arow = c->ad + (uint64_t)i * (uint64_t)c->k;
        for (int64_t jj = 0; jj < c->cols; jj += KC_TILE) {
            int64_t jend = jj + KC_TILE < c->cols ? jj + KC_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                double a = arow[t];
                for (int64_t j = jj; j < jend; j++)
                    orow[j] = fma(a, c->bd[(uint64_t)j * (uint64_t)c->k + (uint64_t)t],
                                  orow[j]);
            }
        }
    }
}

void a_kcore_matmul_nt(double *out, const double *a, const double *b,
                       int64_t m, int64_t k, int64_t cols) {
    memset(out, 0, (size_t)(m * cols) * sizeof(double));
    KcMatmulNtCtx mc = {a, b, out, k, cols};
    if (kc_par_ok((double)m * (double)k * (double)cols)) {
        a_par_for(m, 1, kc_matmul_nt_row, &mc);
        return;
    }
    kc_matmul_nt_row(&mc, 0, m);
}

typedef struct {
    const float *ad, *bd;
    float *out;
    int64_t k, cols;
} KcMatmulNtF32Ctx;

static void kc_matmul_nt_f32_row(void *vctx, int64_t lo, int64_t hi) {
    KcMatmulNtF32Ctx *c = (KcMatmulNtF32Ctx *)vctx;
    for (int64_t i = lo; i < hi; i++) {
        float *orow = c->out + (uint64_t)i * (uint64_t)c->cols;
        const float *arow = c->ad + (uint64_t)i * (uint64_t)c->k;
        for (int64_t jj = 0; jj < c->cols; jj += KC_TILE) {
            int64_t jend = jj + KC_TILE < c->cols ? jj + KC_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                float a = arow[t];
                for (int64_t j = jj; j < jend; j++)
                    orow[j] = fmaf(a, c->bd[(uint64_t)j * (uint64_t)c->k + (uint64_t)t],
                                   orow[j]);
            }
        }
    }
}

void a_kcore_matmul_nt_f32(float *out, const float *a, const float *b,
                           int64_t m, int64_t k, int64_t cols) {
    memset(out, 0, (size_t)(m * cols) * sizeof(float));
    KcMatmulNtF32Ctx mc = {a, b, out, k, cols};
    if (kc_par_ok((double)m * (double)k * (double)cols)) {
        a_par_for(m, 1, kc_matmul_nt_f32_row, &mc);
        return;
    }
    kc_matmul_nt_f32_row(&mc, 0, m);
}

void a_kcore_matmul_f32(float *out, const float *a, const float *b,
                        int64_t m, int64_t k, int64_t cols) {
    memset(out, 0, (size_t)(m * cols) * sizeof(float));
    if (kc_par_ok((double)m * (double)k * (double)cols)) {
        KcMatmulF32Ctx mc = {a, b, out, k, cols};
        a_par_for(m, 1, kc_matmul_f32_row, &mc);
        return;
    }
    KcMatmulF32Ctx mc = {a, b, out, k, cols};
    kc_matmul_f32_row(&mc, 0, m);
}

typedef struct {
    const double *ad, *bd;
    double *out;
    int64_t k, cols, m;   /* m = rows per batch; total rows = nbatch*m */
    int64_t kmn;          /* k*cols: b stride between batches */
} KcBmmCtx;

/* Output row r = (batch, i) with batch = r/m: a is the contiguous
 * (nbatch*m, k) view of (nbatch, m, k), b is (nbatch, k, cols), so batch bb
 * starts at bd + bb*k*cols. Same per-row sequence as kc_matmul_row. */
static void kc_bmm_row(void *vctx, int64_t lo, int64_t hi) {
    KcBmmCtx *c = (KcBmmCtx *)vctx;
    for (int64_t r = lo; r < hi; r++) {
        int64_t batch = r / c->m;
        double *orow = c->out + (uint64_t)r * (uint64_t)c->cols;
        const double *arow = c->ad + (uint64_t)r * (uint64_t)c->k;
        const double *bb = c->bd + (uint64_t)batch * (uint64_t)c->kmn;
        for (int64_t jj = 0; jj < c->cols; jj += KC_TILE) {
            int64_t jend = jj + KC_TILE < c->cols ? jj + KC_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                double a = arow[t];
                const double *brow = bb + (uint64_t)t * (uint64_t)c->cols;
                for (int64_t j = jj; j < jend; j++)
                    orow[j] = fma(a, brow[j], orow[j]);
            }
        }
    }
}

void a_kcore_matmul_batched(double *out, const double *a, const double *b,
                            int64_t nbatch, int64_t m, int64_t k, int64_t cols) {
    int64_t total = nbatch * m;
    memset(out, 0, (size_t)(total * cols) * sizeof(double));
    KcBmmCtx mc = {a, b, out, k, cols, m, k * cols};
    if (kc_par_ok((double)nbatch * (double)m * (double)k * (double)cols)) {
        a_par_for(total, 1, kc_bmm_row, &mc);
        return;
    }
    kc_bmm_row(&mc, 0, total);
}

/* ------------------------------------------------------------------ */
/* attention                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    const double *q, *k;
    double *scores;
    int64_t dk;
} KcAttnCtx;

/* Unscaled score rows: independent dot products, identical accumulation. */
static void kc_attn_score_rows(void *vctx, int64_t lo, int64_t hi) {
    KcAttnCtx *c = (KcAttnCtx *)vctx;
    for (int64_t r = lo; r < hi; r++) {
        const double *krow = c->k + (uint64_t)r * (uint64_t)c->dk;
        c->scores[r] = a_kcore_dot(c->q, krow, (uint64_t)c->dk);
    }
}

static void kc_attn_scores_raw(double *scores, const double *q, const double *k,
                               int64_t nk, int64_t dk) {
    if (kc_par_ok((double)nk * (double)dk)) {
        KcAttnCtx ac = {q, k, scores, dk};
        a_par_for(nk, 1, kc_attn_score_rows, &ac);
        return;
    }
    KcAttnCtx ac = {q, k, scores, dk};
    kc_attn_score_rows(&ac, 0, nk);
}

void a_kcore_attention_scores(double *scores, const double *q, const double *k,
                              int64_t nk, int64_t dk) {
    const double scale = 1.0 / sqrt((double)dk);
    kc_attn_scores_raw(scores, q, k, nk, dk);
    for (int64_t r = 0; r < nk; r++) scores[r] *= scale;
}

void a_kcore_attention(double *out, const double *q, const double *k,
                       const double *v, int64_t nk, int64_t dk, int64_t dv) {
    double *scores = (double *)malloc((size_t)nk * sizeof(double));
    if (!scores) panicf("out of memory");
    const double scale = 1.0 / sqrt((double)dk);
    kc_attn_scores_raw(scores, q, k, nk, dk);
    for (int64_t r = 0; r < nk; r++) scores[r] *= scale;
    /* The softmax reduction and the value mix stay serial: they are the
       only cross-row reductions and keep their exact FP order. */
    double top = scores[0];
    for (int64_t r = 1; r < nk; r++) if (scores[r] > top) top = scores[r];
    double total = 0.0;
    for (int64_t r = 0; r < nk; r++) {
        scores[r] = exp(scores[r] - top);
        total += scores[r];
    }
    memset(out, 0, (size_t)dv * sizeof(double));
    for (int64_t r = 0; r < nk; r++) {
        double w = scores[r] / total;
        const double *vrow = v + (uint64_t)r * (uint64_t)dv;
        for (int64_t c = 0; c < dv; c++) out[c] = fma(w, vrow[c], out[c]);
    }
    free(scores);
}

/* ------------------------------------------------------------------ */
/* softmax                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    const double *xp;
    double *out;
    double shift;
} KcExpCtx;

static void kc_exp_fill(void *vctx, int64_t lo, int64_t hi) {
    KcExpCtx *c = (KcExpCtx *)vctx;
    for (int64_t i = lo; i < hi; i++) c->out[i] = exp(c->xp[i] - c->shift);
}

void a_kcore_softmax(double *out, const double *xp, uint64_t len) {
    double top = xp[0];
    for (uint64_t i = 1; i < len; i++) if (xp[i] > top) top = xp[i];
    /* exp() dominates the cost and is element-independent: fill in
       parallel (identical values), keep the max/sum reductions serial so
       FP ordering — and the result — is unchanged. exp() is ~20x a
       multiply-add, so the work threshold is correspondingly lower. */
    if (len >= ((uint64_t)1 << 17) && a_par_workers() > 1) {
        KcExpCtx ec = {xp, out, top};
        a_par_for((int64_t)len, 16384, kc_exp_fill, &ec);
    } else {
        for (uint64_t i = 0; i < len; i++) out[i] = exp(xp[i] - top);
    }
    double total = 0.0;
    for (uint64_t i = 0; i < len; i++) total += out[i];
    for (uint64_t i = 0; i < len; i++) out[i] /= total;
}

/* ------------------------------------------------------------------ */
/* binary32 twins (see kernel_core.h)                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    const float *xp;
    float *out;
    double shift;
} KcExpF32Ctx;

/* exp() over doubles, truncated into the binary32 output: the fill stays
 * element-independent so it parallelizes exactly like the fp64 core. */
static void kc_exp_f32_fill(void *vctx, int64_t lo, int64_t hi) {
    KcExpF32Ctx *c = (KcExpF32Ctx *)vctx;
    for (int64_t i = lo; i < hi; i++)
        c->out[i] = (float)exp((double)c->xp[i] - c->shift);
}

void a_kcore_softmax_f32(float *out, const float *xp, uint64_t len) {
    double top = (double)xp[0];
    for (uint64_t i = 1; i < len; i++) if ((double)xp[i] > top) top = (double)xp[i];
    if (len >= ((uint64_t)1 << 17) && a_par_workers() > 1) {
        KcExpF32Ctx ec = {xp, out, top};
        a_par_for((int64_t)len, 16384, kc_exp_f32_fill, &ec);
    } else {
        for (uint64_t i = 0; i < len; i++) out[i] = (float)exp((double)xp[i] - top);
    }
    double total = 0.0;
    for (uint64_t i = 0; i < len; i++) total += (double)out[i];
    double inv = total > 0.0 ? 1.0 / total : 0.0;
    for (uint64_t i = 0; i < len; i++) out[i] = (float)((double)out[i] * inv);
}
