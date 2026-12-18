/* linalg.c — dense numeric kernels over list storage.
 *
 * Float list elements are aval words whose payload is the IEEE-754 double
 * bits. Once an aval-mode list has been verified all-double we mark it
 * ARR_F_F64 and hot kernels can read AArr.items as double* directly.
 * Packed integer lists (AArr.iitems) and mixed numeric lists still work
 * through arr_num(), so the fast path never changes semantics.
 */
#include "a_runtime_internal.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Dense-list helpers are shared with math_ew.c via a_runtime_internal.h;
   panic strings are passed through so messages stay identical. */
#define LINALG_NUMMSG "linalg expects numeric arrays"
static inline AArr *as_arr(aval v, const char *what) {
    return a_list_arr(v, what);
}

static AArr *as_arr_opt(aval v, const char *what) {
    if (a_is_none(v)) return NULL;
    return as_arr(v, what);
}

static inline double aval_num(aval v) {
    return a_num_aval(v, LINALG_NUMMSG);
}

static inline double arr_num(const AArr *a, uint64_t i) {
    return a_arr_num(a, i, LINALG_NUMMSG);
}

static const double *f64_ptr(AArr *a) {
    /* f32 storage has no aval items array: promote it once here so the
       callers below keep their single verified-double view. (The dtype-
       tagged entry points added for f32 weights bypass this and read the
       float buffer directly.) */
    if (arr_f32(a)) arr_ensure_aval(a);
    return a_arr_f64_ptr(a);
}

static double *to_f64(const AArr *a, uint64_t n, const char *what) {
    return a_arr_to_f64(a, n, what, LINALG_NUMMSG);
}

/* Returns a raw double view of the first `need` elements, materializing a
 * malloc'd copy into *tmp when the list is not already verified all-double.
 * Caller frees *tmp (NULL when a direct view was returned). */
static const double *as_f64(const AArr *a, uint64_t need, double **tmp,
                            const char *what) {
    return a_arr_as_f64(a, need, tmp, what, LINALG_NUMMSG);
}

/* Tile width for the blocked matmul loops (Mojo/CBLAS-style cache blocking:
 * a 32-wide tile of doubles is 256 bytes, so an output row segment and the
 * 32 B-rows it touches stay hot in L1 while the k loop streams). */
#define LINALG_TILE 32

/* ------------------------------------------------------------------ */
/* binary32 element views and kernels                                  */
/* ------------------------------------------------------------------ */
/* An ARR_F_F32 list reads as a raw float buffer with no conversion, which
   is the whole point of f32 storage: a 20M-weight matmul operand streams
   4 bytes per element instead of 8. Anything else (f64 aval storage, packed
   int, mixed) is promoted into a malloc'd float copy, so a dtype-tagged
   call is total: the kernel never sees a storage kind it cannot read. */
static const float *as_f32(const AArr *a, uint64_t need, float **tmp,
                           const char *what) {
    *tmp = NULL;
    if ((uint64_t)a->h.len < need) panicf("%s too short", what);
    const float *view = a_arr_f32_ptr((AArr *)a);
    if (view) return view;
    float *copy = (float *)malloc((size_t)(need ? need : 1) * sizeof(float));
    if (!copy) panicf("out of memory");
    for (uint64_t i = 0; i < need; i++)
        copy[i] = (float)a_arr_num(a, i, LINALG_NUMMSG);
    *tmp = copy;
    return copy;
}

/* dtype tag carried by every f32-capable kernel entry: 32 selects binary32
   arithmetic and a binary32 result, 0 auto-selects it when every operand is
   already f32 storage, and 64 forces the fp64 path (byte-identical to the
   pre-dtype kernels). */
#define A_LINALG_DTYPE_AUTO 0
#define A_LINALG_DTYPE_F32 32
#define A_LINALG_DTYPE_F64 64

static int want_f32(uint64_t n, aval *argv, uint64_t tagIndex,
                    const AArr **ops, uint64_t nops) {
    int tag = -1;
    if (n > tagIndex) tag = (int)a_int_full(argv[tagIndex]);
    if (tag == A_LINALG_DTYPE_F64) return 0;
    if (tag == A_LINALG_DTYPE_F32) return 1;
    for (uint64_t i = 0; i < nops; i++)
        if (!arr_f32(ops[i])) return 0;
    return 1;
}

typedef struct {
    const float *ad, *bd;
    float *out;
    int64_t k, cols;
} AMatmulF32Ctx;

/* Row worker for the f32 path: same tiled ikj order as matmul_rows, with
   binary32 element reads and binary32 accumulation — the arithmetic a real
   fp32 GEMM runs. */
static void matmul_rows_f32(void *vctx, int64_t lo, int64_t hi) {
    AMatmulF32Ctx *c = (AMatmulF32Ctx *)vctx;
    for (int64_t i = lo; i < hi; i++) {
        float *orow = c->out + (uint64_t)i * (uint64_t)c->cols;
        const float *arow = c->ad + (uint64_t)i * (uint64_t)c->k;
        for (int64_t jj = 0; jj < c->cols; jj += LINALG_TILE) {
            int64_t jend = jj + LINALG_TILE < c->cols ? jj + LINALG_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                float a = arow[t];
                const float *brow = c->bd + (uint64_t)t * (uint64_t)c->cols;
                for (int64_t j = jj; j < jend; j++)
                    orow[j] = fmaf(a, brow[j], orow[j]);
            }
        }
    }
}

static void matmul_f32_serial(const float *ad, const float *bd, float *out,
                              int64_t m, int64_t k, int64_t cols) {
    for (int64_t i = 0; i < m; i++) {
        float *orow = out + (uint64_t)i * (uint64_t)cols;
        const float *arow = ad + (uint64_t)i * (uint64_t)k;
        for (int64_t jj = 0; jj < cols; jj += LINALG_TILE) {
            int64_t jend = jj + LINALG_TILE < cols ? jj + LINALG_TILE : cols;
            for (int64_t t = 0; t < k; t++) {
                float a = arow[t];
                const float *brow = bd + (uint64_t)t * (uint64_t)cols;
                for (int64_t j = jj; j < jend; j++)
                    orow[j] = fmaf(a, brow[j], orow[j]);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* implicit parallelism (rt_pool.c)                                    */
/* ------------------------------------------------------------------ */
/* The kernels below parallelize only across *independent output
   elements*: each worker owns disjoint rows/columns and runs the exact
   same per-element instruction sequence as the serial loop, so results
   are bit-identical. Reduction loops (dot, matvec's i-accumulation,
   attention's value-mix, softmax's total) stay serial to preserve FP
   ordering. Work below ~1M multiply-adds stays serial: dispatch costs
   more than it saves. */
#define LINALG_PAR_MIN ((int64_t)1 << 20)

static int lpar_ok(double work) {
    return work >= (double)LINALG_PAR_MIN && a_par_workers() > 1;
}

typedef struct {
    const double *ad, *bd;
    double *out;
    int64_t k, cols;
} AMatmulCtx;

static void matmul_rows(void *vctx, int64_t lo, int64_t hi) {
    AMatmulCtx *c = (AMatmulCtx *)vctx;
    for (int64_t i = lo; i < hi; i++) {
        double *orow = c->out + (uint64_t)i * (uint64_t)c->cols;
        const double *arow = c->ad + (uint64_t)i * (uint64_t)c->k;
        for (int64_t jj = 0; jj < c->cols; jj += LINALG_TILE) {
            int64_t jend = jj + LINALG_TILE < c->cols ? jj + LINALG_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                double a = arow[t];
                const double *brow = c->bd + (uint64_t)t * (uint64_t)c->cols;
                for (int64_t j = jj; j < jend; j++)
                    orow[j] = fma(a, brow[j], orow[j]);
            }
        }
    }
}

typedef struct {
    const double *ad, *bd;
    double *out;
    int64_t k, cols, m;   /* m = rows per batch; total rows = nbatch*m */
    int64_t kmn;          /* k*cols: b stride between batches */
} ABmmCtx;

/* bmm row worker: output row r = (batch, i) with batch = r/m. a is the
   contiguous (nbatch*m, k) row-major view of (nbatch, m, k); b is
   (nbatch, k, cols) row-major, so batch b starts at bd + batch*k*cols.
   Per-row ikj sequence is identical to matmul_rows -> bit-identical. */
static void bmm_rows(void *vctx, int64_t lo, int64_t hi) {
    ABmmCtx *c = (ABmmCtx *)vctx;
    for (int64_t r = lo; r < hi; r++) {
        int64_t batch = r / c->m;
        double *orow = c->out + (uint64_t)r * (uint64_t)c->cols;
        const double *arow = c->ad + (uint64_t)r * (uint64_t)c->k;
        const double *bb = c->bd + (uint64_t)batch * (uint64_t)c->kmn;
        for (int64_t jj = 0; jj < c->cols; jj += LINALG_TILE) {
            int64_t jend = jj + LINALG_TILE < c->cols ? jj + LINALG_TILE : c->cols;
            for (int64_t t = 0; t < c->k; t++) {
                double a = arow[t];
                const double *brow = bb + (uint64_t)t * (uint64_t)c->cols;
                for (int64_t j = jj; j < jend; j++)
                    orow[j] = fma(a, brow[j], orow[j]);
            }
        }
    }
}

typedef struct {
    const double *x;
    const double *wf;      /* verified all-double view, or NULL */
    const int64_t *wi;     /* packed int view, or NULL */
    const aval *wa;        /* aval view, or NULL */
    const double *bias;    /* NULL when absent (zeros) */
    double *out;
    int64_t nin;
} AMatvecTCtx;

static void matvec_t_rows(void *vctx, int64_t lo, int64_t hi) {
    AMatvecTCtx *c = (AMatvecTCtx *)vctx;
    for (int64_t i = lo; i < hi; i++) {
        uint64_t base = (uint64_t)i * (uint64_t)c->nin;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        int64_t j = 0;
        if (c->wf) {
            const double *wr = c->wf + base;
            for (; j + 4 <= c->nin; j += 4) {
                acc0 = fma(wr[j], c->x[j], acc0);
                acc1 = fma(wr[j + 1], c->x[j + 1], acc1);
                acc2 = fma(wr[j + 2], c->x[j + 2], acc2);
                acc3 = fma(wr[j + 3], c->x[j + 3], acc3);
            }
            for (; j < c->nin; j++) acc0 = fma(wr[j], c->x[j], acc0);
        } else if (c->wi) {
            const int64_t *wr = c->wi + base;
            for (; j + 4 <= c->nin; j += 4) {
                acc0 = fma((double)wr[j], c->x[j], acc0);
                acc1 = fma((double)wr[j + 1], c->x[j + 1], acc1);
                acc2 = fma((double)wr[j + 2], c->x[j + 2], acc2);
                acc3 = fma((double)wr[j + 3], c->x[j + 3], acc3);
            }
            for (; j < c->nin; j++) acc0 = fma((double)wr[j], c->x[j], acc0);
        } else {
            const aval *wr = c->wa + base;
            for (; j + 4 <= c->nin; j += 4) {
                acc0 = fma(aval_num(wr[j]), c->x[j], acc0);
                acc1 = fma(aval_num(wr[j + 1]), c->x[j + 1], acc1);
                acc2 = fma(aval_num(wr[j + 2]), c->x[j + 2], acc2);
                acc3 = fma(aval_num(wr[j + 3]), c->x[j + 3], acc3);
            }
            for (; j < c->nin; j++) acc0 = fma(aval_num(wr[j]), c->x[j], acc0);
        }
        double bias = c->bias ? c->bias[i] : 0.0;
        c->out[i] = ((acc0 + acc1) + (acc2 + acc3)) + bias;
    }
}

typedef struct {
    const double *x;
    const double *wf;      /* verified all-double view, or NULL */
    const int64_t *wi;     /* packed int view, or NULL */
    const aval *wa;        /* aval view, or NULL */
    const double *bias;    /* NULL when absent (zeros) */
    double *out;
    int64_t nin, nout;
} AMatvecJCtx;

/* matvec column-band worker: out[j] for j in [lo,hi) accumulates
   x[i]*w[i,j] with i ascending — the identical per-element sequence the
   serial loop runs, so results are bit-identical. w is [in][out]
   row-major, so each i step reads a contiguous band of the row. */
static void matvec_jcols(void *vctx, int64_t lo, int64_t hi) {
    AMatvecJCtx *c = (AMatvecJCtx *)vctx;
    int64_t nj = hi - lo;
    for (int64_t j = lo; j < hi; j++) c->out[j] = c->bias ? c->bias[j] : 0.0;
    for (int64_t i = 0; i < c->nin; i++) {
        double xi = c->x[i];
        uint64_t base = (uint64_t)i * (uint64_t)c->nout + (uint64_t)lo;
        double *orow = c->out + lo;
        if (c->wf) {
            const double *wr = c->wf + base;
            for (int64_t j = 0; j < nj; j++) orow[j] = fma(xi, wr[j], orow[j]);
        } else if (c->wi) {
            const int64_t *wr = c->wi + base;
            for (int64_t j = 0; j < nj; j++) orow[j] = fma(xi, (double)wr[j], orow[j]);
        } else {
            const aval *wr = c->wa + base;
            for (int64_t j = 0; j < nj; j++) orow[j] = fma(xi, aval_num(wr[j]), orow[j]);
        }
    }
}

typedef struct {
    const double *qp, *kp;
    double *scores;
    int64_t dk;
} AAttnCtx;

static void attn_scores(void *vctx, int64_t lo, int64_t hi) {
    AAttnCtx *c = (AAttnCtx *)vctx;
    for (int64_t r = lo; r < hi; r++) {
        const double *krow = c->kp + (uint64_t)r * (uint64_t)c->dk;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        int64_t t = 0;
        for (; t + 4 <= c->dk; t += 4) {
            acc0 = fma(c->qp[t], krow[t], acc0);
            acc1 = fma(c->qp[t + 1], krow[t + 1], acc1);
            acc2 = fma(c->qp[t + 2], krow[t + 2], acc2);
            acc3 = fma(c->qp[t + 3], krow[t + 3], acc3);
        }
        for (; t < c->dk; t++) acc0 = fma(c->qp[t], krow[t], acc0);
        c->scores[r] = ((acc0 + acc1) + (acc2 + acc3));
    }
}

typedef struct {
    const double *xp;
    double *out;
    double shift;
} AExpCtx;

static void exp_fill(void *vctx, int64_t lo, int64_t hi) {
    AExpCtx *c = (AExpCtx *)vctx;
    for (int64_t i = lo; i < hi; i++) c->out[i] = exp(c->xp[i] - c->shift);
}

static aval f64_list(uint64_t n, const double *src) {
    return a_f64_list(n, src);
}

/* dot(a, b) -> float : sum_i a[i]*b[i] over min(len). 4-way unrolled with
 * fma() so each multiply-add rounds once (single-rounding contraction,
 * like LLVM's fmuladd / Mojo SIMD dot). */
aval bi_linalg_dot(uint64_t n, aval *argv) {
    want_args("linalg_dot", n, 2, 2);
    AArr *aa = as_arr(argv[0], "dot() first argument");
    AArr *bb = as_arr(argv[1], "dot() second argument");
    uint64_t na = aa->h.len, nb = bb->h.len;
    uint64_t m = na < nb ? na : nb;
    const double *ad = f64_ptr(aa), *bd = f64_ptr(bb);
    double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
    uint64_t i = 0;
    if (ad && bd) {
        for (; i + 4 <= m; i += 4) {
            acc0 = fma(ad[i], bd[i], acc0);
            acc1 = fma(ad[i + 1], bd[i + 1], acc1);
            acc2 = fma(ad[i + 2], bd[i + 2], acc2);
            acc3 = fma(ad[i + 3], bd[i + 3], acc3);
        }
        for (; i < m; i++) acc0 = fma(ad[i], bd[i], acc0);
    } else {
        for (; i + 4 <= m; i += 4) {
            acc0 = fma(arr_num(aa, i), arr_num(bb, i), acc0);
            acc1 = fma(arr_num(aa, i + 1), arr_num(bb, i + 1), acc1);
            acc2 = fma(arr_num(aa, i + 2), arr_num(bb, i + 2), acc2);
            acc3 = fma(arr_num(aa, i + 3), arr_num(bb, i + 3), acc3);
        }
        for (; i < m; i++) acc0 = fma(arr_num(aa, i), arr_num(bb, i), acc0);
    }
    return mkdouble((acc0 + acc1) + (acc2 + acc3));
}

/* matvec(x, w, bias, nin, nout) -> list
 * w is stored [in][out] (safetensors Conv1D layout):
 *   out[j] = bias[j] + sum_i x[i] * w[i*nout + j]
 * Sequential w reads, `out` stays cache-hot. */
aval bi_linalg_matvec(uint64_t n, aval *argv) {
    want_args("linalg_matvec", n, 5, 5);
    AArr *xa = as_arr(argv[0], "matvec() vector");
    AArr *wa = as_arr(argv[1], "matvec() weights");
    AArr *ba = as_arr_opt(argv[2], "matvec() bias");
    int64_t nin = a_int_full(argv[3]);
    int64_t nout = a_int_full(argv[4]);
    if (nin <= 0 || nout <= 0) panicf("matvec: bad dims");
    if ((int64_t)xa->h.len < nin) panicf("matvec: x too short");
    if ((int64_t)wa->h.len < nin * nout) panicf("matvec: w too short");
    int has_bias = ba && (int64_t)ba->h.len >= nout;
    double *x = to_f64(xa, (uint64_t)nin, "matvec() vector");
    double *bias = has_bias ? to_f64(ba, (uint64_t)nout, "matvec() bias") : NULL;
    double *out = (double *)malloc((size_t)nout * sizeof(double));
    if (!out) panicf("out of memory");
    if (bias) memcpy(out, bias, (size_t)nout * sizeof(double));
    else memset(out, 0, (size_t)nout * sizeof(double));
    const double *wf = f64_ptr(wa);
    int wp = wf ? 0 : arr_packed(wa);
    if (lpar_ok((double)nin * (double)nout)) {
        /* Column-parallel: each worker owns a contiguous band of output
           columns and runs the identical i-ascending accumulation, so
           every out[j] is bit-identical to the serial result. */
        AMatvecJCtx mc;
        mc.x = x;
        mc.wf = wf;
        mc.wi = wp ? wa->iitems : NULL;
        mc.wa = (!wf && !wp) ? wa->items : NULL;
        mc.bias = has_bias ? bias : NULL;
        mc.out = out;
        mc.nin = nin;
        mc.nout = nout;
        int64_t grain = nout / 64;
        if (grain < 1) grain = 1;
        a_par_for(nout, grain, matvec_jcols, &mc);
    } else {
    for (int64_t i = 0; i < nin; i++) {
        double xi = x[i];
        uint64_t base = (uint64_t)i * (uint64_t)nout;
        if (wf) {
            const double *wr = wf + base;
            for (int64_t j = 0; j < nout; j++) out[j] = fma(xi, wr[j], out[j]);
        } else if (wp) {
            const int64_t *wr = wa->iitems + base;
            for (int64_t j = 0; j < nout; j++) out[j] = fma(xi, (double)wr[j], out[j]);
        } else {
            const aval *wr = wa->items + base;
            for (int64_t j = 0; j < nout; j++) out[j] = fma(xi, aval_num(wr[j]), out[j]);
        }
    }
    }
    aval r = f64_list((uint64_t)nout, out);
    free(out);
    free(x);
    free(bias);
    return r;
}

/* matvec_t(x, w, bias, nout, nin) -> list
 * w is stored [out][in] (row-major, e.g. wte for the tied lm_head):
 *   out[i] = bias[i] + sum_j x[j] * w[i*nin + j] */
aval bi_linalg_matvec_t(uint64_t n, aval *argv) {
    want_args("linalg_matvec_t", n, 5, 5);
    AArr *xa = as_arr(argv[0], "matvec_t() vector");
    AArr *wa = as_arr(argv[1], "matvec_t() weights");
    AArr *ba = as_arr_opt(argv[2], "matvec_t() bias");
    int64_t nout = a_int_full(argv[3]);
    int64_t nin = a_int_full(argv[4]);
    if (nin <= 0 || nout <= 0) panicf("matvec_t: bad dims");
    if ((int64_t)xa->h.len < nin) panicf("matvec_t: x too short");
    if ((int64_t)wa->h.len < nout * nin) panicf("matvec_t: w too short");
    double *x = to_f64(xa, (uint64_t)nin, "matvec_t() vector");
    double *out = (double *)malloc((size_t)nout * sizeof(double));
    if (!out) panicf("out of memory");
    const double *wf = f64_ptr(wa);
    int wp = wf ? 0 : arr_packed(wa);
    int has_bias = ba && (int64_t)ba->h.len >= nout;
    int par = lpar_ok((double)nout * (double)nin);
    double *biasv = NULL;
    if (par && has_bias) biasv = to_f64(ba, (uint64_t)nout, "matvec_t() bias");
    if (par) {
        /* Row-parallel over output rows: identical per-row dot order. */
        AMatvecTCtx mc;
        mc.x = x; mc.out = out; mc.nin = nin;
        mc.wf = wf;
        mc.wi = wp ? wa->iitems : NULL;
        mc.wa = (!wf && !wp) ? wa->items : NULL;
        mc.bias = biasv;
        a_par_for(nout, 1, matvec_t_rows, &mc);
    } else {
    for (int64_t i = 0; i < nout; i++) {
        uint64_t base = (uint64_t)i * (uint64_t)nin;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        int64_t j = 0;
        if (wf) {
            const double *wr = wf + base;
            for (; j + 4 <= nin; j += 4) {
                acc0 = fma(wr[j], x[j], acc0);
                acc1 = fma(wr[j + 1], x[j + 1], acc1);
                acc2 = fma(wr[j + 2], x[j + 2], acc2);
                acc3 = fma(wr[j + 3], x[j + 3], acc3);
            }
            for (; j < nin; j++) acc0 = fma(wr[j], x[j], acc0);
        } else if (wp) {
            const int64_t *wr = wa->iitems + base;
            for (; j + 4 <= nin; j += 4) {
                acc0 = fma((double)wr[j], x[j], acc0);
                acc1 = fma((double)wr[j + 1], x[j + 1], acc1);
                acc2 = fma((double)wr[j + 2], x[j + 2], acc2);
                acc3 = fma((double)wr[j + 3], x[j + 3], acc3);
            }
            for (; j < nin; j++) acc0 = fma((double)wr[j], x[j], acc0);
        } else {
            const aval *wr = wa->items + base;
            for (; j + 4 <= nin; j += 4) {
                acc0 = fma(aval_num(wr[j]), x[j], acc0);
                acc1 = fma(aval_num(wr[j + 1]), x[j + 1], acc1);
                acc2 = fma(aval_num(wr[j + 2]), x[j + 2], acc2);
                acc3 = fma(aval_num(wr[j + 3]), x[j + 3], acc3);
            }
            for (; j < nin; j++) acc0 = fma(aval_num(wr[j]), x[j], acc0);
        }
        double bias = has_bias ? arr_num(ba, (uint64_t)i) : 0.0;
        out[i] = ((acc0 + acc1) + (acc2 + acc3)) + bias;
    }
    }
    aval r = f64_list((uint64_t)nout, out);
    free(out);
    free(x);
    free(biasv);
    return r;
}

/* matmul(a, b, m, k, n) -> flat [f64] of length m*n.
 * a is m×k row-major, b is k×n row-major; out[i*n+j] = sum_t a[i][t]*b[t][j].
 * Blocked ikj order (Mojo/CBLAS-style tiling): the n loop runs in tiles of
 * LINALG_TILE so an output row segment stays in L1 while B rows stream
 * sequentially, and every multiply-add uses fma() (one rounding). */
aval bi_linalg_matmul(uint64_t n, aval *argv) {
    want_args("linalg_matmul", n, 5, 6);
    AArr *aa = as_arr(argv[0], "matmul() left operand");
    AArr *bb = as_arr(argv[1], "matmul() right operand");
    int64_t m = a_int_full(argv[2]);
    int64_t k = a_int_full(argv[3]);
    int64_t cols = a_int_full(argv[4]);
    if (m <= 0 || k <= 0 || cols <= 0) panicf("matmul: bad dims");
    if ((int64_t)aa->h.len < m * k) panicf("matmul: left operand too short");
    if ((int64_t)bb->h.len < k * cols) panicf("matmul: right operand too short");
    if (want_f32(n, argv, 5, (const AArr *[]){ aa, bb }, 2)) {
        /* binary32 path: 4-byte operands in, 4-byte result out, fmaf
           arithmetic — no double staging buffer anywhere. */
        float *ta = NULL, *tb = NULL;
        const float *ad = as_f32(aa, (uint64_t)(m * k), &ta,
                                 "matmul() left operand");
        const float *bd = as_f32(bb, (uint64_t)(k * cols), &tb,
                                 "matmul() right operand");
        float *out = (float *)malloc((size_t)(m * cols) * sizeof(float));
        if (!out) panicf("out of memory");
        memset(out, 0, (size_t)(m * cols) * sizeof(float));
        if (lpar_ok((double)m * (double)k * (double)cols)) {
            AMatmulF32Ctx mc = { ad, bd, out, k, cols };
            a_par_for(m, 1, matmul_rows_f32, &mc);
        } else {
            matmul_f32_serial(ad, bd, out, m, k, cols);
        }
        aval r = a_f32_list((uint64_t)(m * cols), out);
        free(out);
        free(ta);
        free(tb);
        return r;
    }
    double *ta = NULL, *tb = NULL;
    const double *ad = as_f64(aa, (uint64_t)(m * k), &ta, "matmul() left operand");
    const double *bd = as_f64(bb, (uint64_t)(k * cols), &tb, "matmul() right operand");
    double *out = (double *)malloc((size_t)(m * cols) * sizeof(double));
    if (!out) panicf("out of memory");
    memset(out, 0, (size_t)(m * cols) * sizeof(double));
    if (lpar_ok((double)m * (double)k * (double)cols)) {
        /* Row-parallel: each output row is computed by exactly one worker
           with the identical ikj sequence, so results are bit-identical. */
        AMatmulCtx mc = { ad, bd, out, k, cols };
        a_par_for(m, 1, matmul_rows, &mc);
    } else {
        for (int64_t i = 0; i < m; i++) {
            double *orow = out + (uint64_t)i * (uint64_t)cols;
            const double *arow = ad + (uint64_t)i * (uint64_t)k;
            for (int64_t jj = 0; jj < cols; jj += LINALG_TILE) {
                int64_t jend = jj + LINALG_TILE < cols ? jj + LINALG_TILE : cols;
                for (int64_t t = 0; t < k; t++) {
                    double a = arow[t];
                    const double *brow = bd + (uint64_t)t * (uint64_t)cols;
                    for (int64_t j = jj; j < jend; j++)
                        orow[j] = fma(a, brow[j], orow[j]);
                }
            }
        }
    }
    aval r = f64_list((uint64_t)(m * cols), out);
    free(out);
    free(ta);
    free(tb);
    return r;
}

/* bmm(a, b, nbatch, m, k, n) -> flat [f64] of length nbatch*m*n.
 * Batched matmul with equal contiguous batch dims (no broadcasting):
 * a is (nbatch, m, k) row-major — equivalently a dense (nbatch*m, k)
 * matrix — and b is (nbatch, k, n) row-major; out[bb,i,j] =
 * sum_t a[bb,i,t]*b[bb,t,j]. Parallel over the nbatch*m output rows;
 * each row runs the identical tiled ikj sequence as bi_linalg_matmul,
 * so results are bit-identical to calling linalg_matmul per batch. */
aval bi_linalg_bmm(uint64_t n, aval *argv) {
    want_args("linalg_bmm", n, 6, 6);
    AArr *aa = as_arr(argv[0], "bmm() left operand");
    AArr *bb = as_arr(argv[1], "bmm() right operand");
    int64_t nb = a_int_full(argv[2]);
    int64_t m = a_int_full(argv[3]);
    int64_t k = a_int_full(argv[4]);
    int64_t cols = a_int_full(argv[5]);
    if (nb <= 0 || m <= 0 || k <= 0 || cols <= 0) panicf("bmm: bad dims");
    if ((int64_t)aa->h.len < nb * m * k) panicf("bmm: left operand too short");
    if ((int64_t)bb->h.len < nb * k * cols) panicf("bmm: right operand too short");
    double *ta = NULL, *tb = NULL;
    const double *ad = as_f64(aa, (uint64_t)(nb * m * k), &ta, "bmm() left operand");
    const double *bd = as_f64(bb, (uint64_t)(nb * k * cols), &tb, "bmm() right operand");
    int64_t total = nb * m;
    double *out = (double *)malloc((size_t)(total * cols) * sizeof(double));
    if (!out) panicf("out of memory");
    memset(out, 0, (size_t)(total * cols) * sizeof(double));
    if (lpar_ok((double)nb * (double)m * (double)k * (double)cols)) {
        ABmmCtx mc = { ad, bd, out, k, cols, m, k * cols };
        a_par_for(total, 1, bmm_rows, &mc);
    } else {
        ABmmCtx mc = { ad, bd, out, k, cols, m, k * cols };
        bmm_rows(&mc, 0, total);
    }
    aval r = f64_list((uint64_t)(total * cols), out);
    free(out);
    free(ta);
    free(tb);
    return r;
}

typedef struct {
    const double *ap, *bp;
    double *out;
    int64_t d1, d2;      /* contract len, free len */
} AEvDotCtx;

/* einsum2 opi=0 worker: work item w = (batch bb = w/d2, column j = w%d2)
   computes out[bb*d2+j] = sum_i a[bb*d1+i] * b[(bb*d2+j)*d1+i] — a batched
   vec x mat^T dot. Same 4-way fma accumulation order as linalg_dot /
   attn_scores, so results are bit-identical to per-batch matvec_t. */
static void einsum2_dvm(void *vctx, int64_t lo, int64_t hi) {
    AEvDotCtx *c = (AEvDotCtx *)vctx;
    for (int64_t w = lo; w < hi; w++) {
        int64_t bb = w / c->d2;
        int64_t j = w - bb * c->d2;
        const double *arow = c->ap + (uint64_t)bb * (uint64_t)c->d1;
        const double *brow = c->bp + ((uint64_t)bb * (uint64_t)c->d2 +
                                      (uint64_t)j) * (uint64_t)c->d1;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        int64_t i = 0;
        for (; i + 4 <= c->d1; i += 4) {
            acc0 = fma(arow[i], brow[i], acc0);
            acc1 = fma(arow[i + 1], brow[i + 1], acc1);
            acc2 = fma(arow[i + 2], brow[i + 2], acc2);
            acc3 = fma(arow[i + 3], brow[i + 3], acc3);
        }
        for (; i < c->d1; i++) acc0 = fma(arow[i], brow[i], acc0);
        c->out[(uint64_t)bb * (uint64_t)c->d2 + (uint64_t)j] =
            ((acc0 + acc1) + (acc2 + acc3));
    }
}

typedef struct {
    const double *ap, *bp;
    double *out;
    int64_t d1, d2, nchunks;
} AEvMmCtx;

/* einsum2 opi=1 worker: work item w = (batch bb = w/nchunks, column chunk
   cj) accumulates out[bb*d2 + j] = sum_i a[bb*d1+i] * b[(bb*d1+i)*d2+j]
   for j in a 512-wide band — a batched vec x mat product. i-ascending
   fma per output column, identical to the serial linalg_matvec loop. */
static void einsum2_vmm(void *vctx, int64_t lo, int64_t hi) {
    AEvMmCtx *c = (AEvMmCtx *)vctx;
    const int64_t chunk = 512;
    for (int64_t w = lo; w < hi; w++) {
        int64_t bb = w / c->nchunks;
        int64_t cj = w - bb * c->nchunks;
        int64_t jlo = cj * chunk;
        int64_t jhi = jlo + chunk;
        if (jhi > c->d2) jhi = c->d2;
        const double *arow = c->ap + (uint64_t)bb * (uint64_t)c->d1;
        const double *bbase = c->bp + (uint64_t)bb * (uint64_t)c->d1 *
                               (uint64_t)c->d2;
        double *orow = c->out + (uint64_t)bb * (uint64_t)c->d2;
        for (int64_t i = 0; i < c->d1; i++) {
            double xi = arow[i];
            const double *brow = bbase + (uint64_t)i * (uint64_t)c->d2;
            for (int64_t j = jlo; j < jhi; j++)
                orow[j] = fma(xi, brow[j], orow[j]);
        }
    }
}

/* einsum2(opi, a, b, nbatch, d1, d2) -> flat [f64] of length nbatch*d2.
 * Batched vec x mat kernels backing std.math einsum's attention fast
 * paths ("hd,htd->ht" and "ht,htd->hd" patterns):
 *   opi=0: a is (nbatch, d1), b is (nbatch, d2, d1) row-major —
 *          out[bb,j] = sum_i a[bb,i] * b[bb,j,i]   (contract b's last axis)
 *   opi=1: a is (nbatch, d1), b is (nbatch, d1, d2) row-major —
 *          out[bb,j] = sum_i a[bb,i] * b[bb,i,j]   (contract b's first
 *          matrix axis)
 * a is always (nbatch, d1) and the contracted length is d1 in both modes;
 * b's total length is nbatch*d1*d2 either way. */
aval bi_linalg_einsum2(uint64_t n, aval *argv) {
    want_args("linalg_einsum2", n, 6, 6);
    int64_t opi = expect_int64(argv[0], "einsum2 op");
    AArr *aa = as_arr(argv[1], "einsum2() vector operand");
    AArr *bb = as_arr(argv[2], "einsum2() matrix operand");
    int64_t nb = a_int_full(argv[3]);
    int64_t d1 = a_int_full(argv[4]);
    int64_t d2 = a_int_full(argv[5]);
    if (opi != 0 && opi != 1) panicf("einsum2: bad op %lld",
                                      (long long)opi);
    if (nb <= 0 || d1 <= 0 || d2 <= 0) panicf("einsum2: bad dims");
    if ((int64_t)aa->h.len < nb * d1) panicf("einsum2: vector operand too short");
    if ((int64_t)bb->h.len < nb * d1 * d2)
        panicf("einsum2: matrix operand too short");
    double *ta = NULL, *tb = NULL;
    const double *ad = as_f64(aa, (uint64_t)(nb * d1), &ta,
                              "einsum2() vector operand");
    const double *bd = as_f64(bb, (uint64_t)(nb * d1 * d2), &tb,
                              "einsum2() matrix operand");
    double *out = (double *)malloc((size_t)(nb * d2) * sizeof(double));
    if (!out) panicf("out of memory");
    if (opi == 0) {
        int64_t total = nb * d2;
        if (lpar_ok((double)nb * (double)d1 * (double)d2)) {
            AEvDotCtx mc = { ad, bd, out, d1, d2 };
            a_par_for(total, 1, einsum2_dvm, &mc);
        } else {
            AEvDotCtx mc = { ad, bd, out, d1, d2 };
            einsum2_dvm(&mc, 0, total);
        }
    } else {
        memset(out, 0, (size_t)(nb * d2) * sizeof(double));
        int64_t nchunks = (d2 + 511) / 512;
        int64_t total = nb * nchunks;
        if (lpar_ok((double)nb * (double)d1 * (double)d2)) {
            AEvMmCtx mc = { ad, bd, out, d1, d2, nchunks };
            a_par_for(total, 1, einsum2_vmm, &mc);
        } else {
            AEvMmCtx mc = { ad, bd, out, d1, d2, nchunks };
            einsum2_vmm(&mc, 0, total);
        }
    }
    aval r = f64_list((uint64_t)(nb * d2), out);
    free(out);
    free(ta);
    free(tb);
    return r;
}

/* softmax(x) -> [f64]. Numerically stable: subtract the max before exp(),
 * so arbitrarily large logits never overflow. */
/* f32 softmax: binary32 storage in and out (half the memory traffic) with
   the max/sum reductions still in double, so the probabilities are not
   degraded by a single-precision accumulator. */
static aval softmax_f32(AArr *xa, uint64_t len) {
    float *tmp = NULL;
    const float *xp = as_f32(xa, len, &tmp, "softmax() argument");
    float *out = (float *)malloc((size_t)len * sizeof(float));
    if (!out) panicf("out of memory");
    double top = (double)xp[0];
    for (uint64_t i = 1; i < len; i++)
        if ((double)xp[i] > top) top = (double)xp[i];
    double total = 0.0;
    for (uint64_t i = 0; i < len; i++) total += exp((double)xp[i] - top);
    double inv = total > 0.0 ? 1.0 / total : 0.0;
    for (uint64_t i = 0; i < len; i++)
        out[i] = (float)(exp((double)xp[i] - top) * inv);
    aval r = a_f32_list(len, out);
    free(out);
    free(tmp);
    return r;
}

aval bi_linalg_softmax(uint64_t n, aval *argv) {
    want_args("linalg_softmax", n, 1, 2);
    AArr *xa = as_arr(argv[0], "softmax() argument");
    uint64_t len = xa->h.len;
    if (len == 0) panicf("softmax: empty input");
    if (want_f32(n, argv, 1, (const AArr *[]){ xa }, 1))
        return softmax_f32(xa, len);
    double *tmp = NULL;
    const double *xp = as_f64(xa, len, &tmp, "softmax() argument");
    double *out = (double *)malloc((size_t)len * sizeof(double));
    if (!out) panicf("out of memory");
    double top = xp[0];
    for (uint64_t i = 1; i < len; i++) if (xp[i] > top) top = xp[i];
    /* exp() dominates the cost and is element-independent: fill in
       parallel (identical values), keep the max/sum reductions serial so
       FP ordering — and the result — is unchanged. exp() is ~20x a
       multiply-add, so the work threshold is correspondingly lower. */
    if (len >= ((uint64_t)1 << 17) && a_par_workers() > 1) {
        AExpCtx ec = { xp, out, top };
        a_par_for((int64_t)len, 16384, exp_fill, &ec);
    } else {
        for (uint64_t i = 0; i < len; i++) out[i] = exp(xp[i] - top);
    }
    double total = 0.0;
    for (uint64_t i = 0; i < len; i++) total += out[i];
    for (uint64_t i = 0; i < len; i++) out[i] /= total;
    aval r = f64_list(len, out);
    free(out);
    free(tmp);
    return r;
}

/* attention(q, k, v, nk, dk, dv) -> [f64] of length dv.
 * Single-query scaled dot-product attention, fully fused in one pass with no
 * intermediate lists (Mojo-style kernel fusion):
 *   scores[r] = dot(q, k[r]) / sqrt(dk); w = softmax(scores);
 *   out[c]    = sum_r w[r] * v[r][c].
 * k is nk×dk row-major, v is nk×dv row-major. */
aval bi_linalg_attention(uint64_t n, aval *argv) {
    want_args("linalg_attention", n, 6, 6);
    AArr *qa = as_arr(argv[0], "attention() query");
    AArr *ka = as_arr(argv[1], "attention() keys");
    AArr *va = as_arr(argv[2], "attention() values");
    int64_t nk = a_int_full(argv[3]);
    int64_t dk = a_int_full(argv[4]);
    int64_t dv = a_int_full(argv[5]);
    if (nk <= 0 || dk <= 0 || dv <= 0) panicf("attention: bad dims");
    if ((int64_t)qa->h.len < dk) panicf("attention: query too short");
    if ((int64_t)ka->h.len < nk * dk) panicf("attention: keys too short");
    if ((int64_t)va->h.len < nk * dv) panicf("attention: values too short");
    double *tq = NULL, *tk = NULL, *tv = NULL;
    const double *qp = as_f64(qa, (uint64_t)dk, &tq, "attention() query");
    const double *kp = as_f64(ka, (uint64_t)(nk * dk), &tk, "attention() keys");
    const double *vp = as_f64(va, (uint64_t)(nk * dv), &tv, "attention() values");
    double *scores = (double *)malloc((size_t)nk * sizeof(double));
    double *out = (double *)malloc((size_t)dv * sizeof(double));
    if (!scores || !out) panicf("out of memory");
    const double scale = 1.0 / sqrt((double)dk);
    if (lpar_ok((double)nk * (double)dk)) {
        /* Score rows are independent dot products: parallel over r with
           the identical accumulation order per row (bit-identical). The
           softmax reduction and value-mix below stay serial. */
        AAttnCtx ac = { qp, kp, scores, dk };
        a_par_for(nk, 1, attn_scores, &ac);
        for (int64_t r = 0; r < nk; r++) scores[r] *= scale;
    } else {
    for (int64_t r = 0; r < nk; r++) {
        const double *krow = kp + (uint64_t)r * (uint64_t)dk;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        int64_t t = 0;
        for (; t + 4 <= dk; t += 4) {
            acc0 = fma(qp[t], krow[t], acc0);
            acc1 = fma(qp[t + 1], krow[t + 1], acc1);
            acc2 = fma(qp[t + 2], krow[t + 2], acc2);
            acc3 = fma(qp[t + 3], krow[t + 3], acc3);
        }
        for (; t < dk; t++) acc0 = fma(qp[t], krow[t], acc0);
        scores[r] = ((acc0 + acc1) + (acc2 + acc3)) * scale;
    }
    }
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
        const double *vrow = vp + (uint64_t)r * (uint64_t)dv;
        for (int64_t c = 0; c < dv; c++)
            out[c] = fma(w, vrow[c], out[c]);
    }
    aval result = f64_list((uint64_t)dv, out);
    free(scores);
    free(out);
    free(tq);
    free(tk);
    free(tv);
    return result;
}

/* ------------------------------------------------------------------ */
/* f32s: bulk little-endian f32 -> [f64] decode                        */
/* ------------------------------------------------------------------ */

/* f32s(data, byte_offset, count) -> [f64]
 * Decodes `count` IEEE-754 binary32 values (little-endian byte order, the
 * safetensors/npz convention) starting at byte_offset inside a String or
 * Bytes buffer. Each element is independent, so the range splits across
 * the pool with bit-identical results. The output list is born verified
 * all-double (ARR_F_F64 + GC_F_NOSCAN), so linalg kernels read it as raw
 * doubles — this is the fast path for loading binary weight files without
 * a per-element decode loop in generated code. */
typedef struct {
    const unsigned char *src;
    aval *dst;
    uint64_t byte0;
} AF32sCtx;

static void f32s_chunk(void *vctx, int64_t lo, int64_t hi) {
    AF32sCtx *c = (AF32sCtx *)vctx;
    const unsigned char *p = c->src + c->byte0 + (uint64_t)lo * 4u;
    for (int64_t i = lo; i < hi; i++, p += 4) {
        uint32_t bits = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                        ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        union { uint32_t u; float f; } cvt;
        cvt.u = bits;
        c->dst[i] = mkdouble((double)cvt.f);
    }
}

aval bi_f32s(uint64_t n, aval *argv) {
    want_args("f32s", n, 3, 3);
    const char *data;
    uint64_t dlen;
    AObj *o = obj_of(argv[0]);
    if (o && o->type == T_BYTES) {
        ABytes *b = (ABytes *)o;
        data = b->data;
        dlen = b->h.len;
    } else {
        data = str_data(argv[0], &dlen);
    }
    int64_t off = a_int_full(argv[1]);
    int64_t count = a_int_full(argv[2]);
    if (off < 0 || count < 0)
        panicf("f32s: negative byte offset or count");
    if ((uint64_t)off > dlen || (uint64_t)count > (dlen - (uint64_t)off) / 4u ||
        (uint64_t)count > UINT32_MAX)
        panicf("f32s: range out of bounds");
    AArr *a = (AArr *)xmalloc(sizeof(AArr));
    a->h.type = T_LIST;
    a->h.len = (uint32_t)count;
    a->h.cap = (uint64_t)count;
    a->items = (aval *)xmalloc((size_t)(count ? count : 1) * sizeof(aval));
    a->iitems = NULL;
    a->flags = ARR_F_F64;
    a_gc_set_noscan(a->items, 1);   /* all-double items: no pointers inside */
    AF32sCtx c = { (const unsigned char *)data, a->items, (uint64_t)off };
    a_par_for(count, (int64_t)1 << 16, f32s_chunk, &c);
    return mkobj(a);
}
