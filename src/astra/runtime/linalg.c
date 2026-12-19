/* linalg.c — dense numeric kernels over list storage.
 *
 * Float list elements are aval words whose payload is the IEEE-754 double
 * bits. Once an aval-mode list has been verified all-double we mark it
 * ARR_F_F64 and hot kernels can read AArr.items as double* directly.
 * Packed integer lists (AArr.iitems) and mixed numeric lists still work
 * through arr_num(), so the fast path never changes semantics.
 */
#include "a_runtime_internal.h"
#include "kernel_core.h"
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
    if (arr_f32(a) || arr_half(a)) arr_ensure_aval(a);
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

static aval f64_list(uint64_t n, const double *src) {
    return a_f64_list(n, src);
}

/* dot(a, b) -> float : sum_i a[i]*b[i] over min(len). The all-double fast
 * path is the shared 4-way fma core; packed/mixed lists keep the per-element
 * accessor loop. */
aval bi_linalg_dot(uint64_t n, aval *argv) {
    want_args("linalg_dot", n, 2, 2);
    AArr *aa = as_arr(argv[0], "dot() first argument");
    AArr *bb = as_arr(argv[1], "dot() second argument");
    uint64_t na = aa->h.len, nb = bb->h.len;
    uint64_t m = na < nb ? na : nb;
    const double *ad = f64_ptr(aa), *bd = f64_ptr(bb);
    if (ad && bd) return mkdouble(a_kcore_dot(ad, bd, m));
    double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
    uint64_t i = 0;
    for (; i + 4 <= m; i += 4) {
        acc0 = fma(arr_num(aa, i), arr_num(bb, i), acc0);
        acc1 = fma(arr_num(aa, i + 1), arr_num(bb, i + 1), acc1);
        acc2 = fma(arr_num(aa, i + 2), arr_num(bb, i + 2), acc2);
        acc3 = fma(arr_num(aa, i + 3), arr_num(bb, i + 3), acc3);
    }
    for (; i < m; i++) acc0 = fma(arr_num(aa, i), arr_num(bb, i), acc0);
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
    const double *wf = f64_ptr(wa);
    if (wf) {
        a_kcore_matvec(out, x, wf, has_bias ? bias : NULL, nin, nout);
    } else {
        /* Packed / mixed lists: per-element accessor accumulation, serial. */
        if (bias) memcpy(out, bias, (size_t)nout * sizeof(double));
        else memset(out, 0, (size_t)nout * sizeof(double));
        int wp = arr_packed(wa);
        for (int64_t i = 0; i < nin; i++) {
            double xi = x[i];
            uint64_t base = (uint64_t)i * (uint64_t)nout;
            if (wp) {
                const int64_t *wr = wa->iitems + base;
                for (int64_t j = 0; j < nout; j++)
                    out[j] = fma(xi, (double)wr[j], out[j]);
            } else {
                const aval *wr = wa->items + base;
                for (int64_t j = 0; j < nout; j++)
                    out[j] = fma(xi, aval_num(wr[j]), out[j]);
            }
        }
    }
    aval r = f64_list((uint64_t)nout, out);
    free(out);
    free(x);
    free(bias);
    return r;
}

/* Nested [out][in] weights: what std:nn.linear and every A-level model hold
 * natively. Detected so the same entry point serves both layouts without the
 * caller flattening a matrix per call (a 64x64 flatten is ~4k appends, dearer
 * than the multiply it enables).
 *
 * The nested path accumulates each output element with ONE fma chain in
 * ascending j and adds the bias last, which is exactly the arithmetic of the
 * `acc = acc + row[j] * x[j]` loop it replaces, so results are bit-identical
 * to the A-level path (the flat path's four-way accumulator split is not).
 * Rows are independent, so splitting them across the pool keeps that. */
typedef struct {
    AArr *w;
    const double *x;
    double *out;
    AArr *bias;
    int64_t nin;
    const double *res;   /* NULL for matvec_t, else the residual to add last */
} AMatvecTNestedCtx;

static int matvec_t_nested(AArr *w, int64_t nout, int64_t nin) {
    if ((int64_t)w->h.len != nout) return 0;
    for (int64_t i = 0; i < nout; i++) {
        AObj *ro = obj_of(arr_elem(w, (uint64_t)i));
        if (!ro || ro->type != T_LIST) return 0;
        if ((int64_t)((AArr *)ro)->h.len < nin) return 0;
    }
    return 1;
}

static void matvec_t_nested_rows(void *vctx, int64_t lo, int64_t hi) {
    AMatvecTNestedCtx *c = (AMatvecTNestedCtx *)vctx;
    for (int64_t i = lo; i < hi; i++) {
        AArr *row = (AArr *)obj_of(arr_elem(c->w, (uint64_t)i));
        double *tmp = NULL;
        const double *wr = as_f64(row, (uint64_t)c->nin, &tmp, "matvec_t() weights");
        double acc = 0.0;
        for (int64_t j = 0; j < c->nin; j++) acc = fma(wr[j], c->x[j], acc);
        if (c->bias) acc = acc + arr_num(c->bias, (uint64_t)i);
        c->out[i] = c->res ? c->res[i] + acc : acc;
        free(tmp);
    }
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
    if (matvec_t_nested(wa, nout, nin)) {
        double *x = to_f64(xa, (uint64_t)nin, "matvec_t() vector");
        double *out = (double *)malloc((size_t)nout * sizeof(double));
        if (!out) panicf("out of memory");
        int nested_bias = ba && (int64_t)ba->h.len >= nout;
        AMatvecTNestedCtx nc = {wa, x, out, nested_bias ? ba : NULL, nin, NULL};
        if (lpar_ok((double)nout * (double)nin))
            a_par_for(nout, 1, matvec_t_nested_rows, &nc);
        else
            matvec_t_nested_rows(&nc, 0, nout);
        aval r = f64_list((uint64_t)nout, out);
        free(out);
        free(x);
        return r;
    }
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

/* matmul(a, b, m, k, n, dtype?) -> flat [f64] of length m*n.
 * a is m×k row-major, b is k×n row-major; out[i*n+j] = sum_t a[i][t]*b[t][j].
 * Shared cache-tiled ikj core (kernel_core.h). A dtype tag of 32 — or no tag
 * with both operands already f32 storage — runs the binary32 twin and returns
 * flat [f32]; 64 or no tag otherwise keeps the fp64 path byte-identical. */
aval bi_linalg_matmul(uint64_t n, aval *argv) {
    want_args("linalg_matmul", n, 5, 7);
    AArr *aa = as_arr(argv[0], "matmul() left operand");
    AArr *bb = as_arr(argv[1], "matmul() right operand");
    int64_t m = a_int_full(argv[2]);
    int64_t k = a_int_full(argv[3]);
    int64_t cols = a_int_full(argv[4]);
    /* Optional layout tag: 1 means the right operand is stored transposed,
       i.e. b is [cols][k] row-major and the result is a @ b^T. That is the
       layout a transposed view already has, so Q@K^T costs one multiply. */
    int64_t layout = (n > 6) ? a_int_full(argv[6]) : 0;
    if (layout != 0 && layout != 1)
        panicf("matmul: layout must be 0 (b is [k][n]) or 1 (b is [n][k])");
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
        if (layout == 1) a_kcore_matmul_nt_f32(out, ad, bd, m, k, cols);
        else a_kcore_matmul_f32(out, ad, bd, m, k, cols);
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
    if (layout == 1) a_kcore_matmul_nt(out, ad, bd, m, k, cols);
    else a_kcore_matmul(out, ad, bd, m, k, cols);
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
 * sum_t a[bb,i,t]*b[bb,t,j]. Same per-row ikj sequence as bi_linalg_matmul,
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
    a_kcore_matmul_batched(out, ad, bd, nb, m, k, cols);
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

/* f32 softmax: binary32 storage in and out (half the memory traffic); the
   arithmetic is the fp64 shared core's binary32 twin (kernel_core.h), so the
   max/sum reductions stay in double and the probabilities are not degraded
   by a single-precision accumulator. */
static aval softmax_f32(AArr *xa, uint64_t len) {
    float *tmp = NULL;
    const float *xp = as_f32(xa, len, &tmp, "softmax() argument");
    float *out = (float *)malloc((size_t)len * sizeof(float));
    if (!out) panicf("out of memory");
    a_kcore_softmax_f32(out, xp, len);
    aval r = a_f32_list(len, out);
    free(out);
    free(tmp);
    return r;
}

/* softmax(x, dtype?) -> [f64]. Numerically stable max-subtracted softmax from the
 * shared core; a dtype tag of 32 (or no tag on f32 storage) returns flat [f32]
 * from the binary32 twin with double reductions. */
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
    a_kcore_softmax(out, xp, len);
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
    double *out = (double *)malloc((size_t)dv * sizeof(double));
    if (!out) panicf("out of memory");
    a_kcore_attention(out, qp, kp, vp, nk, dk, dv);
    aval result = f64_list((uint64_t)dv, out);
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

/* ------------------------------------------------------------------ */
/* bulk_decode: dtype-tagged little-endian array decode -> [f64]       */
/* ------------------------------------------------------------------ */

/* Element kinds for bulk_decode's dtype argument (string name or code). */
enum {
    BD_F64 = 0, BD_F32, BD_F16, BD_BF16, BD_I64, BD_I32, BD_I16, BD_I8,
    BD_U32, BD_U16, BD_U8, BD_KIND_COUNT
};

static const uint8_t g_bd_size[BD_KIND_COUNT] = {8, 4, 2, 2, 8, 4, 2, 1, 4, 2, 1};

static int bulk_decode_kind(const char *who, aval v) {
    AObj *o = obj_of(v);
    if (o && o->type == T_STR) {
        const char *s = str_data(v, NULL);
        if (s) {
            if (!strcmp(s, "f8") || !strcmp(s, "f64")) return BD_F64;
            if (!strcmp(s, "f4") || !strcmp(s, "f32")) return BD_F32;
            if (!strcmp(s, "f2") || !strcmp(s, "f16")) return BD_F16;
            if (!strcmp(s, "bf16") || !strcmp(s, "bfloat16") || !strcmp(s, "bf")) return BD_BF16;
            if (!strcmp(s, "i8") || !strcmp(s, "i64")) return BD_I64;
            if (!strcmp(s, "i4") || !strcmp(s, "i32")) return BD_I32;
            if (!strcmp(s, "i2") || !strcmp(s, "i16")) return BD_I16;
            if (!strcmp(s, "i1") || !strcmp(s, "i8bit")) return BD_I8;
            if (!strcmp(s, "u4") || !strcmp(s, "u32")) return BD_U32;
            if (!strcmp(s, "u2") || !strcmp(s, "u16")) return BD_U16;
            if (!strcmp(s, "u1") || !strcmp(s, "u8")) return BD_U8;
        }
        panicf("%s: unknown dtype", who);
    }
    int64_t d = a_int_full(v);
    if (d < 0 || d >= BD_KIND_COUNT) panicf("%s: dtype code out of range", who);
    return (int)d;
}

/* IEEE binary16 -> double (round-trip exact: every half is a double). */
static double bd_half_to_double(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    int32_t exp = (int32_t)((h >> 10) & 0x1Fu);
    uint32_t mant = h & 0x3FFu;
    if (exp == 0x1F) {
        uint32_t f = sign | 0x7F800000u | (mant ? 0x400000u : 0u);
        float r;
        memcpy(&r, &f, 4);
        return (double)r;
    }
    if (exp == 0) {
        if (mant == 0) {
            uint32_t f = sign;
            float r;
            memcpy(&r, &f, 4);
            return (double)r;
        }
        /* subnormal half: mant * 2^-24 */
        return ldexp((double)mant, -24) * (sign ? -1.0 : 1.0);
    }
    uint32_t f = sign | ((uint32_t)(exp - 15 + 127) << 23) | (mant << 13);
    float r;
    memcpy(&r, &f, 4);
    return (double)r;
}

typedef struct {
    const unsigned char *src;
    aval *dst;
    uint64_t byte0;
    uint64_t esz;
    int kind;
} ABulkDecodeCtx;

/* Each element is independent and the payload has already been bounds
 * checked against the buffer length, so the range splits across the pool
 * with bit-identical results and no over-read. */
static void bulk_decode_chunk(void *vctx, int64_t lo, int64_t hi) {
    ABulkDecodeCtx *c = (ABulkDecodeCtx *)vctx;
    const unsigned char *p = c->src + c->byte0 + (uint64_t)lo * c->esz;
    for (int64_t i = lo; i < hi; i++) {
        switch (c->kind) {
            case BD_F64: {
                double v;
                memcpy(&v, p, 8);
                c->dst[i] = mkdouble(v);
                p += 8;
                break;
            }
            case BD_F32: {
                float v;
                memcpy(&v, p, 4);
                c->dst[i] = mkdouble((double)v);
                p += 4;
                break;
            }
            case BD_F16: {
                uint16_t h;
                memcpy(&h, p, 2);
                c->dst[i] = mkdouble(bd_half_to_double(h));
                p += 2;
                break;
            }
            case BD_BF16: {
                uint16_t h;
                memcpy(&h, p, 2);
                c->dst[i] = mkdouble(a_half_to_double(h, 1));
                p += 2;
                break;
            }
            case BD_I64: {
                int64_t v;
                memcpy(&v, p, 8);
                c->dst[i] = mkdouble((double)v);
                p += 8;
                break;
            }
            case BD_I32: {
                int32_t v;
                memcpy(&v, p, 4);
                c->dst[i] = mkdouble((double)v);
                p += 4;
                break;
            }
            case BD_I16: {
                int16_t v;
                memcpy(&v, p, 2);
                c->dst[i] = mkdouble((double)v);
                p += 2;
                break;
            }
            case BD_I8: {
                int8_t v;
                memcpy(&v, p, 1);
                c->dst[i] = mkdouble((double)v);
                p += 1;
                break;
            }
            case BD_U32: {
                uint32_t v;
                memcpy(&v, p, 4);
                c->dst[i] = mkdouble((double)v);
                p += 4;
                break;
            }
            case BD_U16: {
                uint16_t v;
                memcpy(&v, p, 2);
                c->dst[i] = mkdouble((double)v);
                p += 2;
                break;
            }
            default: {
                uint8_t v;
                memcpy(&v, p, 1);
                c->dst[i] = mkdouble((double)v);
                p += 1;
                break;
            }
        }
    }
}

/* bulk_decode(data, byte_offset, count, dtype) -> [f64]
 *
 * The generic form of `f32s`: decodes `count` little-endian elements of the
 * given dtype out of a String or Bytes buffer into a freshly allocated f64
 * list, with the same ARR_F_F64 + GC_F_NOSCAN guarantees, so array code can
 * read the result as raw doubles. dtype is a name ("f8", "f4", "f2", "i8",
 * "i4", "i2", "i1", "u4", "u2", "u1", or the C-style "f64"/"i64"/... spelled
 * aliases) or its index in that order.
 *
 * The range is validated before any read: `off + count*itemsize` must fit
 * inside the buffer, so a truncated payload panics here instead of reading
 * past the allocation. All supported host targets are little-endian, which
 * is what the NumPy/safetensors containers this backs also require. */
aval bi_bulk_decode(uint64_t n, aval *argv) {
    want_args("bulk_decode", n, 4, 4);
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
    int kind = bulk_decode_kind("bulk_decode", argv[3]);
    uint64_t esz = g_bd_size[kind];
    if (off < 0 || count < 0)
        panicf("bulk_decode: negative byte offset or count");
    if ((uint64_t)off > dlen || (uint64_t)count > (dlen - (uint64_t)off) / esz ||
        (uint64_t)count > UINT32_MAX)
        panicf("bulk_decode: range out of bounds");
    AArr *a = (AArr *)xmalloc(sizeof(AArr));
    a->store = NULL;   /* not sharing a CoW store */
    a->stride = 1;
    a->h.type = T_LIST;
    a->h.len = (uint32_t)count;
    a->h.cap = (uint64_t)count;
    a->items = (aval *)xmalloc((size_t)(count ? count : 1) * sizeof(aval));
    a->iitems = NULL;
    a->flags = ARR_F_F64;
    a_gc_set_noscan(a->items, 1);   /* all-double items: no pointers inside */
    ABulkDecodeCtx c = { (const unsigned char *)data, a->items, (uint64_t)off, esz, kind };
    a_par_for(count, (int64_t)1 << 16, bulk_decode_chunk, &c);
    return mkobj(a);
}

/* f16s(src, off, count) / bf16s(src, off, count): a list whose element
   storage IS the 16-bit buffer at `off` in `src`. No widening, no per-element
   work beyond the bounds check and one memcpy, which is what keeps loading a
   half-precision checkpoint at memcpy speed instead of the f64 widening the
   old bulk_decode path paid. */
static aval half_from_payload(const char *who, uint64_t n, aval *argv, int bf16) {
    want_args(who, n, 3, 3);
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
    if (off < 0 || count < 0) panicf("%s: negative byte offset or count", who);
    if ((uint64_t)off > dlen || (uint64_t)count > (dlen - (uint64_t)off) / 2u ||
        (uint64_t)count > UINT32_MAX)
        panicf("%s: range out of bounds", who);
    return a_half_list((uint64_t)count, (const uint16_t *)(const void *)(data + off), bf16);
}

aval bi_f16s(uint64_t n, aval *argv) { return half_from_payload("f16s", n, argv, 0); }
aval bi_bf16s(uint64_t n, aval *argv) { return half_from_payload("bf16s", n, argv, 1); }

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
    a->store = NULL;   /* not sharing a CoW store */
    a->stride = 1;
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

/* matvec_add_t(residual, x, w, bias, nout, nin) -> list
 * out[i] = residual[i] + (bias[i] + sum_j x[j] * w[i][j])
 * The nested-row matvec with the residual folded into the write, so the
 * caller's `residual + W x + b` needs no intermediate row. The inner
 * fma chain, the bias placement and the final add are the arithmetic of
 * `_add(residual, matvec_t(x, w, bias, nout, nin))`, in that operand order.
 * Requires the nested [out][in] layout: the flat path's accumulator split is
 * not the same arithmetic, so there is no fused version of it here. */
aval bi_linalg_matvec_add_t(uint64_t n, aval *argv) {
    want_args("matvec_add_t", n, 6, 6);
    AArr *ra = as_arr(argv[0], "matvec_add_t() residual");
    AArr *xa = as_arr(argv[1], "matvec_add_t() vector");
    AArr *wa = as_arr(argv[2], "matvec_add_t() weights");
    AArr *ba = as_arr_opt(argv[3], "matvec_add_t() bias");
    int64_t nout = a_int_full(argv[4]);
    int64_t nin = a_int_full(argv[5]);
    if (nin <= 0 || nout <= 0) panicf("matvec_add_t: bad dims");
    if ((int64_t)ra->h.len != nout)
        panicf("matvec_add_t: residual has %llu elements, expected %lld",
               (unsigned long long)ra->h.len, (long long)nout);
    if ((int64_t)xa->h.len < nin) panicf("matvec_add_t: x too short");
    if (!matvec_t_nested(wa, nout, nin))
        panicf("matvec_add_t: weights are not nested [out][in] rows");
    double *x = to_f64(xa, (uint64_t)nin, "matvec_add_t() vector");
    double *res = to_f64(ra, (uint64_t)nout, "matvec_add_t() residual");
    double *out = (double *)malloc((size_t)nout * sizeof(double));
    if (!out) panicf("out of memory");
    int nested_bias = ba && (int64_t)ba->h.len >= nout;
    AMatvecTNestedCtx nc = {wa, x, out, nested_bias ? ba : NULL, nin, res};
    if (lpar_ok((double)nout * (double)nin))
        a_par_for(nout, 1, matvec_t_nested_rows, &nc);
    else
        matvec_t_nested_rows(&nc, 0, nout);
    aval r = f64_list((uint64_t)nout, out);
    free(out);
    free(x);
    free(res);
    return r;
}
