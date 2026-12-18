/* kernels.c — native kernels behind the `kernel_ops` module.
 *
 * `std:kernel_ops` is the dense-array kernel layer A's numeric surface is
 * written on top of (see `std/math`): elementwise fused maps, reductions,
 * matrix products, activations, normalizations, attention and the 1-D
 * convolution/pool/quantization primitives. Every name documented in
 * `frontend/name-resolution/builtin_docs_kernels.hpp` is implemented here.
 *
 * Conventions:
 *   - 1-D kernels take and return flat `[f64]`/`[number]` lists.
 *   - 2-D kernels take nested `[[number]]` lists (a flat list is read as a
 *     single row) and return nested `[[f64]]` lists, matching the
 *     documented `-> [[number]]` signatures.
 *   - Binary fused ops require equal lengths — broadcasting is the A
 *     layer's job (ufuncs.astra), exactly like math_ew.c.
 *   - Reductions over a packed-int list produce an int, everything else a
 *     float, mirroring `sum`/`len` semantics of the interpreter.
 *   - Numerics are bit-identical to the A fallbacks: the same libm calls,
 *     the same max/subtract/exp/sum order, `f64` accumulation.
 */
#include "a_runtime_internal.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define KNUMMSG "kernel_ops expects numeric arrays"

/* ------------------------------------------------------------------ */
/* list <-> double view helpers (same scheme as linalg.c / math_ew.c)  */
/* ------------------------------------------------------------------ */

static AArr *as_arr(aval v, const char *what) {
    return a_list_arr(v, what);
}

static inline double arr_num(const AArr *a, uint64_t i) {
    return a_arr_num(a, i, KNUMMSG);
}

static const double *as_f64(const AArr *a, uint64_t need, double **tmp,
                            const char *what) {
    return a_arr_as_f64(a, need, tmp, what, KNUMMSG);
}

static aval f64_list(uint64_t n, const double *src) {
    return a_f64_list(n, src);
}

/* Flat double view of a 1-D argument plus its length. */
typedef struct {
    const double *p;
    uint64_t len;
    double *tmp;
} KVec;

static KVec kvec(const char *what, aval v) {
    AArr *a = as_arr(v, what);
    KVec k;
    k.len = a->h.len;
    k.p = as_f64(a, k.len, &k.tmp, what);
    return k;
}

static void kvec_free(KVec *k) {
    free(k->tmp);
    k->tmp = NULL;
}

/* Row-major double buffer for a 2-D argument: nested lists are flattened
 * row by row (each row must be the same length as the first); a flat list
 * is a single row. */
typedef struct {
    double *data;   /* owned */
    uint64_t rows, cols;
} KMat;

static void kmat_free(KMat *m) {
    free(m->data);
    m->data = NULL;
}

static KMat kmat(const char *what, aval v) {
    KMat m;
    AArr *outer = as_arr(v, what);
    m.rows = outer->h.len;
    m.cols = 0;
    m.data = NULL;
    if (m.rows == 0) return m;
    arr_ensure_aval(outer);
    aval first = outer->items[0];
    AObj *fo = obj_of(first);
    if (!fo || fo->type != T_LIST) {
        /* flat: one row */
        m.cols = m.rows;
        m.rows = 1;
        double *tmp = NULL;
        const double *p = as_f64(outer, m.cols, &tmp, what);
        m.data = (double *)malloc((size_t)(m.cols ? m.cols : 1) * sizeof(double));
        if (!m.data) panicf("out of memory");
        memcpy(m.data, p, (size_t)m.cols * sizeof(double));
        free(tmp);
        return m;
    }
    m.cols = ((AArr *)fo)->h.len;
    m.data = (double *)malloc((size_t)(m.rows * (m.cols ? m.cols : 1)) *
                              sizeof(double));
    if (!m.data) panicf("out of memory");
    for (uint64_t r = 0; r < m.rows; r++) {
        AArr *row = as_arr(outer->items[r], what);
        if (row->h.len != m.cols)
            panicf("%s: ragged rows (row %llu has %llu elements, expected %llu)",
                   what, (unsigned long long)r, (unsigned long long)row->h.len,
                   (unsigned long long)m.cols);
        double *tmp = NULL;
        const double *p = as_f64(row, m.cols, &tmp, what);
        memcpy(m.data + (size_t)r * (size_t)m.cols, p,
               (size_t)m.cols * sizeof(double));
        free(tmp);
    }
    return m;
}

/* New nested [[f64]] list from a row-major buffer. The outer list is built
 * first and each row is stored into its (already-reachable) item slot, so
 * no intermediate is invisible to the conservative collector. */
static aval knest(uint64_t rows, uint64_t cols, const double *data) {
    aval zero = a_mkdouble(0.0);
    aval *seed = (aval *)malloc((size_t)(rows ? rows : 1) * sizeof(aval));
    if (!seed) panicf("out of memory");
    for (uint64_t r = 0; r < rows; r++) seed[r] = zero;
    aval out = a_list_new(rows, seed);
    free(seed);
    AArr *outer = a_list_arr(out, "kernel_ops result");
    for (uint64_t r = 0; r < rows; r++)
        outer->items[r] = f64_list(cols, data + (size_t)r * (size_t)cols);
    return out;
}

/* ------------------------------------------------------------------ */
/* elementwise kernels                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    double x, y;   /* operand pair */
} KBin;

static aval map1(const char *name, uint64_t n, aval *argv, double (*fn)(double)) {
    want_args(name, n, 1, 1);
    KVec a = kvec(name, argv[0]);
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = fn(a.p[i]);
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

static aval map2(const char *name, uint64_t n, aval *argv,
                 double (*fn)(double, double)) {
    want_args(name, n, 2, 2);
    KVec a = kvec(name, argv[0]);
    KVec b = kvec(name, argv[1]);
    if (a.len != b.len)
        panicf("%s: length mismatch (%llu vs %llu)", name,
               (unsigned long long)a.len, (unsigned long long)b.len);
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = fn(a.p[i], b.p[i]);
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    kvec_free(&b);
    return r;
}

static double f_add(double x, double y) { return x + y; }
static double f_sub(double x, double y) { return x - y; }
static double f_mul(double x, double y) { return x * y; }
static double f_min(double x, double y) { return x < y ? x : y; }
static double f_max(double x, double y) { return x > y ? x : y; }
static double f_sqrt(double x) { return sqrt(x); }
static double f_exp(double x) { return exp(x); }
static double f_log(double x) { return log(x); }
static double f_recip(double x) { return 1.0 / x; }
static double f_relu(double x) { return x > 0.0 ? x : 0.0; }
static double f_sigmoid(double x) {
    /* 1 / (1 + e^-x), overflow-free both ways. */
    if (x >= 0.0) {
        double e = exp(-x);
        return 1.0 / (1.0 + e);
    }
    double e = exp(x);
    return e / (1.0 + e);
}
static double f_tanh(double x) {
    if (isinf(x)) return x > 0.0 ? 1.0 : -1.0;
    double e = exp(-2.0 * fabs(x));
    double t = (1.0 - e) / (1.0 + e);
    return x < 0.0 ? -t : t;
}
static double f_gelu(double x) {
    /* Exact GELU: 0.5 * x * (1 + erf(x / sqrt(2))). */
    return 0.5 * x * (1.0 + erf(x * 0.7071067811865476));
}
static double f_silu(double x) { return x * f_sigmoid(x); }
static double f_softplus(double x) {
    /* log(1 + e^x), stable: max(x, 0) + log1p(e^-|x|). */
    double ax = fabs(x);
    if (ax > 30.0) return x > 0.0 ? x : 0.0;
    return (x > 0.0 ? x : 0.0) + log1p(exp(-ax));
}
static double f_mish(double x) { return x * f_tanh(f_softplus(x)); }

/* div / pow keep IEEE semantics (0/0 -> NaN, x/0 -> +-inf) so they agree
 * with math_ew.c rather than trapping. */
static double f_div(double x, double y) {
    if (y == 0.0) {
        if (x == 0.0 || x != x || y != y) return NAN;
        return copysign(HUGE_VAL, x) * copysign(1.0, y);
    }
    double r = x / y;
    return r != r ? NAN : r;
}

static double f_pow(double x, double y) {
    if (x == 0.0 && y < 0.0) return HUGE_VAL;
    double r = pow(x, y);
    return r != r ? NAN : r;
}

aval kernels_fused_add(uint64_t n, aval *argv) {
    return map2("kernel_ops.fused_add", n, argv, f_add);
}
aval kernels_fused_sub(uint64_t n, aval *argv) {
    return map2("kernel_ops.fused_sub", n, argv, f_sub);
}
aval kernels_fused_mul(uint64_t n, aval *argv) {
    return map2("kernel_ops.fused_mul", n, argv, f_mul);
}
aval kernels_fused_div(uint64_t n, aval *argv) {
    return map2("kernel_ops.fused_div", n, argv, f_div);
}
aval kernels_fused_min(uint64_t n, aval *argv) {
    return map2("kernel_ops.fused_min", n, argv, f_min);
}
aval kernels_fused_max(uint64_t n, aval *argv) {
    return map2("kernel_ops.fused_max", n, argv, f_max);
}
aval kernels_fused_pow(uint64_t n, aval *argv) {
    return map2("kernel_ops.fused_pow", n, argv, f_pow);
}
aval kernels_fused_sqrt(uint64_t n, aval *argv) {
    return map1("kernel_ops.fused_sqrt", n, argv, f_sqrt);
}
aval kernels_fused_exp(uint64_t n, aval *argv) {
    return map1("kernel_ops.fused_exp", n, argv, f_exp);
}
aval kernels_fused_log(uint64_t n, aval *argv) {
    return map1("kernel_ops.fused_log", n, argv, f_log);
}
aval kernels_fused_reciprocal(uint64_t n, aval *argv) {
    return map1("kernel_ops.fused_reciprocal", n, argv, f_recip);
}
aval kernels_relu(uint64_t n, aval *argv) {
    return map1("kernel_ops.relu", n, argv, f_relu);
}
aval kernels_sigmoid(uint64_t n, aval *argv) {
    return map1("kernel_ops.sigmoid", n, argv, f_sigmoid);
}
aval kernels_tanh(uint64_t n, aval *argv) {
    return map1("kernel_ops.tanh", n, argv, f_tanh);
}
aval kernels_gelu(uint64_t n, aval *argv) {
    return map1("kernel_ops.gelu", n, argv, f_gelu);
}
aval kernels_silu(uint64_t n, aval *argv) {
    return map1("kernel_ops.silu", n, argv, f_silu);
}
aval kernels_softplus(uint64_t n, aval *argv) {
    return map1("kernel_ops.softplus", n, argv, f_softplus);
}
aval kernels_mish(uint64_t n, aval *argv) {
    return map1("kernel_ops.mish", n, argv, f_mish);
}

/* fused_mul_add(a, b, c) -> a*b + c, single rounding via fma(). */
aval kernels_fused_mul_add(uint64_t n, aval *argv) {
    want_args("kernel_ops.fused_mul_add", n, 3, 3);
    KVec a = kvec("kernel_ops.fused_mul_add", argv[0]);
    KVec b = kvec("kernel_ops.fused_mul_add", argv[1]);
    KVec c = kvec("kernel_ops.fused_mul_add", argv[2]);
    if (a.len != b.len || a.len != c.len)
        panicf("kernel_ops.fused_mul_add: length mismatch");
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = fma(a.p[i], b.p[i], c.p[i]);
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    kvec_free(&b);
    kvec_free(&c);
    return r;
}

/* fused_scale(xs, scale) -> xs * scale. */
aval kernels_fused_scale(uint64_t n, aval *argv) {
    want_args("kernel_ops.fused_scale", n, 2, 2);
    KVec a = kvec("kernel_ops.fused_scale", argv[0]);
    double s = a_num_aval(argv[1], "kernel_ops.fused_scale expects a numeric scale");
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = a.p[i] * s;
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* fused_clamp(xs, low, high) -> min(max(x, low), high). */
aval kernels_fused_clamp(uint64_t n, aval *argv) {
    want_args("kernel_ops.fused_clamp", n, 3, 3);
    KVec a = kvec("kernel_ops.fused_clamp", argv[0]);
    double lo = a_num_aval(argv[1], "kernel_ops.fused_clamp expects a numeric low");
    double hi = a_num_aval(argv[2], "kernel_ops.fused_clamp expects a numeric high");
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) {
        double v = a.p[i];
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        out[i] = v;
    }
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* bias_relu(xs, bias) -> max(x + bias, 0) as floats. */
aval kernels_bias_relu(uint64_t n, aval *argv) {
    want_args("kernel_ops.bias_relu", n, 2, 2);
    KVec a = kvec("kernel_ops.bias_relu", argv[0]);
    double bias = a_num_aval(argv[1], "kernel_ops.bias_relu expects a numeric bias");
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) {
        double v = a.p[i] + bias;
        out[i] = v > 0.0 ? v : 0.0;
    }
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* elu(xs, alpha) -> x if x > 0 else alpha * (e^x - 1). */
aval kernels_elu(uint64_t n, aval *argv) {
    want_args("kernel_ops.elu", n, 2, 2);
    KVec a = kvec("kernel_ops.elu", argv[0]);
    double alpha = a_num_aval(argv[1], "kernel_ops.elu expects a numeric alpha");
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) {
        double x = a.p[i];
        out[i] = x > 0.0 ? x : alpha * (exp(x) - 1.0);
    }
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* leaky_relu(xs, alpha) -> x if x >= 0 else alpha * x. */
aval kernels_leaky_relu(uint64_t n, aval *argv) {
    want_args("kernel_ops.leaky_relu", n, 2, 2);
    KVec a = kvec("kernel_ops.leaky_relu", argv[0]);
    double alpha = a_num_aval(argv[1], "kernel_ops.leaky_relu expects a numeric alpha");
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) {
        double x = a.p[i];
        out[i] = x >= 0.0 ? x : alpha * x;
    }
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* normalize(xs) -> L2-normalized vector (a zero vector stays zero). */
aval kernels_normalize(uint64_t n, aval *argv) {
    want_args("kernel_ops.normalize", n, 1, 1);
    KVec a = kvec("kernel_ops.normalize", argv[0]);
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    double total = 0.0;
    for (uint64_t i = 0; i < a.len; i++) total = fma(a.p[i], a.p[i], total);
    double norm = sqrt(total);
    double inv = norm > 0.0 ? 1.0 / norm : 0.0;
    for (uint64_t i = 0; i < a.len; i++) out[i] = a.p[i] * inv;
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* ------------------------------------------------------------------ */
/* reductions                                                          */
/* ------------------------------------------------------------------ */

/* True when every element is an int (packed storage counts). Mirrors the
 * interpreter's int-preserving reductions such as `sum`. */
static int list_all_int(AArr *a) {
    if (arr_packed(a)) return 1;
    if (arr_boolb(a) || arr_f32(a)) return 0;
    for (uint64_t i = 0; i < a->h.len; i++)
        if (!a_is_int(a->items[i])) return 0;
    return 1;
}

/* Reductions over an int list stay ints (matching `sum`/`a_reduce`); any
 * other numeric list yields a float. */
static aval num_or_int(aval src, double d) {
    AObj *o = obj_of(src);
    if (o && o->type == T_LIST && list_all_int((AArr *)o) &&
        d == floor(d) && d >= -9.2e18 && d <= 9.2e18)
        return mkint_full((int64_t)d);
    return mkdouble(d);
}

static aval reduce_sum(const char *name, uint64_t n, aval *argv) {
    want_args(name, n, 1, 1);
    KVec a = kvec(name, argv[0]);
    double acc = 0.0;
    for (uint64_t i = 0; i < a.len; i++) acc += a.p[i];
    aval r = num_or_int(argv[0], acc);
    kvec_free(&a);
    return r;
}

static aval reduce_prod(const char *name, uint64_t n, aval *argv) {
    want_args(name, n, 1, 1);
    KVec a = kvec(name, argv[0]);
    if (a.len == 0) panicf("%s: empty input", name);
    double acc = 1.0;
    for (uint64_t i = 0; i < a.len; i++) acc *= a.p[i];
    aval r = num_or_int(argv[0], acc);
    kvec_free(&a);
    return r;
}

static aval reduce_extreme(const char *name, uint64_t n, aval *argv, int want_max) {
    want_args(name, n, 1, 1);
    KVec a = kvec(name, argv[0]);
    if (a.len == 0) panicf("%s: empty input", name);
    double acc = a.p[0];
    for (uint64_t i = 0; i < a.len; i++)
        if (want_max ? (a.p[i] > acc) : (a.p[i] < acc)) acc = a.p[i];
    aval r = num_or_int(argv[0], acc);
    kvec_free(&a);
    return r;
}

static aval reduce_arg(const char *name, uint64_t n, aval *argv, int want_max) {
    want_args(name, n, 1, 1);
    KVec a = kvec(name, argv[0]);
    if (a.len == 0) panicf("%s: empty input", name);
    uint64_t best = 0;
    for (uint64_t i = 1; i < a.len; i++)
        if (want_max ? (a.p[i] > a.p[best]) : (a.p[i] < a.p[best])) best = i;
    kvec_free(&a);
    return mkint_full((int64_t)best);
}

/* Population mean / variance / std; var is the biased (1/n) estimate, the
 * same one stats.var uses by default. */
static aval reduce_moments(const char *name, uint64_t n, aval *argv, int mode) {
    want_args(name, n, 1, 1);
    KVec a = kvec(name, argv[0]);
    if (a.len == 0) panicf("%s: empty input", name);
    double mean = 0.0;
    for (uint64_t i = 0; i < a.len; i++) mean += a.p[i];
    mean /= (double)a.len;
    if (mode == 0) {
        kvec_free(&a);
        return mkdouble(mean);
    }
    double acc = 0.0;
    for (uint64_t i = 0; i < a.len; i++) {
        double dv = a.p[i] - mean;
        acc = fma(dv, dv, acc);
    }
    acc /= (double)a.len;
    kvec_free(&a);
    return mkdouble(mode == 1 ? acc : sqrt(acc));
}

/* Vector norm: ord 1 = sum |x|, ord 2 = sqrt(sum x^2). */
aval kernels_reduce_norm(uint64_t n, aval *argv) {
    want_args("kernel_ops.reduce_norm", n, 2, 2);
    KVec a = kvec("kernel_ops.reduce_norm", argv[0]);
    int64_t ord = a_int_full(argv[1]);
    if (ord != 1 && ord != 2) panicf("kernel_ops.reduce_norm: ord must be 1 or 2");
    double acc = 0.0;
    if (ord == 1) {
        for (uint64_t i = 0; i < a.len; i++) acc += fabs(a.p[i]);
    } else {
        for (uint64_t i = 0; i < a.len; i++) acc = fma(a.p[i], a.p[i], acc);
        acc = sqrt(acc);
    }
    kvec_free(&a);
    return mkdouble(acc);
}

aval kernels_reduce_sum(uint64_t n, aval *argv) { return reduce_sum("kernel_ops.reduce_sum", n, argv); }
aval kernels_reduce_prod(uint64_t n, aval *argv) { return reduce_prod("kernel_ops.reduce_prod", n, argv); }
aval kernels_reduce_max(uint64_t n, aval *argv) { return reduce_extreme("kernel_ops.reduce_max", n, argv, 1); }
aval kernels_reduce_min(uint64_t n, aval *argv) { return reduce_extreme("kernel_ops.reduce_min", n, argv, 0); }
aval kernels_reduce_argmax(uint64_t n, aval *argv) { return reduce_arg("kernel_ops.argmax", n, argv, 1); }
aval kernels_reduce_argmin(uint64_t n, aval *argv) { return reduce_arg("kernel_ops.argmin", n, argv, 0); }
aval kernels_reduce_mean(uint64_t n, aval *argv) { return reduce_moments("kernel_ops.reduce_mean", n, argv, 0); }
aval kernels_reduce_var(uint64_t n, aval *argv) { return reduce_moments("kernel_ops.reduce_var", n, argv, 1); }
aval kernels_reduce_std(uint64_t n, aval *argv) { return reduce_moments("kernel_ops.reduce_std", n, argv, 2); }

/* dot(a, b) -> sum of the elementwise product over the shared prefix. */
aval kernels_dot(uint64_t n, aval *argv) {
    want_args("kernel_ops.dot", n, 2, 2);
    KVec a = kvec("kernel_ops.dot", argv[0]);
    KVec b = kvec("kernel_ops.dot", argv[1]);
    uint64_t m = a.len < b.len ? a.len : b.len;
    double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
    uint64_t i = 0;
    for (; i + 4 <= m; i += 4) {
        acc0 = fma(a.p[i], b.p[i], acc0);
        acc1 = fma(a.p[i + 1], b.p[i + 1], acc1);
        acc2 = fma(a.p[i + 2], b.p[i + 2], acc2);
        acc3 = fma(a.p[i + 3], b.p[i + 3], acc3);
    }
    for (; i < m; i++) acc0 = fma(a.p[i], b.p[i], acc0);
    double total = (acc0 + acc1) + (acc2 + acc3);
    int is_int = list_all_int(as_arr(argv[0], "kernel_ops.dot")) &&
                 list_all_int(as_arr(argv[1], "kernel_ops.dot"));
    kvec_free(&a);
    kvec_free(&b);
    if (is_int) return mkint_full((int64_t)total);
    return mkdouble(total);
}

/* ------------------------------------------------------------------ */
/* matrix kernels                                                      */
/* ------------------------------------------------------------------ */

/* matvec(mat, vec) -> [f64]: out[j] = sum_i mat[i][j] * vec[i]. */
aval kernels_matvec(uint64_t n, aval *argv) {
    want_args("kernel_ops.matvec", n, 2, 2);
    KMat m = kmat("kernel_ops.matvec", argv[0]);
    KVec x = kvec("kernel_ops.matvec", argv[1]);
    if (m.rows == 0 || m.cols == 0) panicf("kernel_ops.matvec: empty matrix");
    if (m.rows != x.len)
        panicf("kernel_ops.matvec: vector length %llu does not match %llu rows",
               (unsigned long long)x.len, (unsigned long long)m.rows);
    double *out = (double *)malloc((size_t)m.cols * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t j = 0; j < m.cols; j++) out[j] = 0.0;
    for (uint64_t i = 0; i < m.rows; i++) {
        double xv = x.p[i];
        const double *row = m.data + (size_t)i * (size_t)m.cols;
        for (uint64_t j = 0; j < m.cols; j++) out[j] = fma(xv, row[j], out[j]);
    }
    aval r = f64_list(m.cols, out);
    free(out);
    kmat_free(&m);
    kvec_free(&x);
    return r;
}

/* matmul(a, b) -> [[f64]]: tiled ikj product, the same accumulation order
 * as linalg_matmul so results match the `matmul` builtin exactly. */
aval kernels_matmul(uint64_t n, aval *argv) {
    want_args("kernel_ops.matmul", n, 2, 2);
    KMat a = kmat("kernel_ops.matmul", argv[0]);
    KMat b = kmat("kernel_ops.matmul", argv[1]);
    if (a.cols != b.rows)
        panicf("kernel_ops.matmul: shape mismatch (%llux%llu @ %llux%llu)",
               (unsigned long long)a.rows, (unsigned long long)a.cols,
               (unsigned long long)b.rows, (unsigned long long)b.cols);
    double *out = (double *)malloc((size_t)(a.rows * b.cols) * sizeof(double));
    if (!out) panicf("out of memory");
    memset(out, 0, (size_t)(a.rows * b.cols) * sizeof(double));
    for (uint64_t i = 0; i < a.rows; i++) {
        double *orow = out + (size_t)i * (size_t)b.cols;
        const double *arow = a.data + (size_t)i * (size_t)a.cols;
        for (uint64_t t = 0; t < a.cols; t++) {
            double av = arow[t];
            const double *brow = b.data + (size_t)t * (size_t)b.cols;
            for (uint64_t j = 0; j < b.cols; j++) orow[j] = fma(av, brow[j], orow[j]);
        }
    }
    aval r = knest(a.rows, b.cols, out);
    free(out);
    kmat_free(&a);
    kmat_free(&b);
    return r;
}

/* transpose(mat) -> [[f64]]. */
aval kernels_transpose(uint64_t n, aval *argv) {
    want_args("kernel_ops.transpose", n, 1, 1);
    KMat m = kmat("kernel_ops.transpose", argv[0]);
    double *out = (double *)malloc((size_t)(m.rows && m.cols ? m.rows * m.cols : 1) *
                                   sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < m.rows; i++)
        for (uint64_t j = 0; j < m.cols; j++)
            out[(size_t)j * (size_t)m.rows + i] = m.data[(size_t)i * (size_t)m.cols + j];
    aval r = knest(m.cols, m.rows, out);
    free(out);
    kmat_free(&m);
    return r;
}

/* outer(a, b) -> [[f64]] with out[i][j] = a[i] * b[j]. */
aval kernels_outer(uint64_t n, aval *argv) {
    want_args("kernel_ops.outer", n, 2, 2);
    KVec a = kvec("kernel_ops.outer", argv[0]);
    KVec b = kvec("kernel_ops.outer", argv[1]);
    double *out = (double *)malloc((size_t)(a.len && b.len ? a.len * b.len : 1) *
                                   sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++)
        for (uint64_t j = 0; j < b.len; j++)
            out[(size_t)i * (size_t)b.len + j] = a.p[i] * b.p[j];
    aval r = knest(a.len, b.len, out);
    free(out);
    kvec_free(&a);
    kvec_free(&b);
    return r;
}

/* eye(n) -> n x n identity as [[i64]]. */
aval kernels_eye(uint64_t n, aval *argv) {
    want_args("kernel_ops.eye", n, 1, 1);
    int64_t sz = a_int_full(argv[0]);
    if (sz < 0) panicf("kernel_ops.eye: negative size");
    double *d = (double *)malloc((size_t)(sz ? sz * sz : 1) * sizeof(double));
    if (!d) panicf("out of memory");
    for (int64_t i = 0; i < sz * sz; i++) d[i] = 0.0;
    for (int64_t i = 0; i < sz; i++) d[(size_t)i * (size_t)sz + i] = 1.0;
    aval r = knest((uint64_t)sz, (uint64_t)sz, d);
    free(d);
    return r;
}

/* trace(mat) -> sum of the main diagonal (int for packed-int input). */
aval kernels_trace(uint64_t n, aval *argv) {
    want_args("kernel_ops.trace", n, 1, 1);
    KMat m = kmat("kernel_ops.trace", argv[0]);
    uint64_t d = m.rows < m.cols ? m.rows : m.cols;
    double acc = 0.0;
    for (uint64_t i = 0; i < d; i++) acc += m.data[(size_t)i * (size_t)m.cols + i];
    kmat_free(&m);
    return mkdouble(acc);
}

/* diag(mat) -> main diagonal as [f64]. */
aval kernels_diag(uint64_t n, aval *argv) {
    want_args("kernel_ops.diag", n, 1, 1);
    KMat m = kmat("kernel_ops.diag", argv[0]);
    uint64_t d = m.rows < m.cols ? m.rows : m.cols;
    double *out = (double *)malloc((size_t)(d ? d : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < d; i++) out[i] = m.data[(size_t)i * (size_t)m.cols + i];
    aval r = f64_list(d, out);
    free(out);
    kmat_free(&m);
    return r;
}

/* ------------------------------------------------------------------ */
/* shape constructors                                                  */
/* ------------------------------------------------------------------ */

/* Read a shape argument (`[2, 3]`, or a bare int) and its total size. */
static uint64_t read_shape(const char *name, aval v, uint64_t *dims,
                           uint64_t *ndims) {
    AObj *o = obj_of(v);
    uint64_t total = 1;
    if (o && o->type == T_LIST) {
        AArr *a = (AArr *)o;
        if (a->h.len == 0) panicf("%s: empty shape", name);
        if (a->h.len > 8) panicf("%s: shape has too many dimensions", name);
        for (uint64_t i = 0; i < a->h.len; i++) {
            int64_t d = (int64_t)arr_num(a, i);
            if (d < 0) panicf("%s: negative dimension %lld", name, (long long)d);
            dims[i] = (uint64_t)d;
            total *= (uint64_t)d;
        }
        *ndims = a->h.len;
        return total;
    }
    int64_t d = a_int_full(v);
    if (d < 0) panicf("%s: negative dimension %lld", name, (long long)d);
    dims[0] = (uint64_t)d;
    *ndims = 1;
    return (uint64_t)d;
}

/* Wrap a flat row-major buffer into the nested shape `dims[0..ndims)`. A
 * 1-D shape yields a flat list, as the docs' `zeros(shape) -> array`
 * contract implies. */
static aval shape_wrap(const uint64_t *dims, uint64_t ndims, const double *data) {
    if (ndims <= 1) return f64_list(ndims ? dims[0] : 0, data);
    uint64_t rows = dims[0];
    uint64_t inner = 1;
    for (uint64_t i = 1; i < ndims; i++) inner *= dims[i];
    if (ndims == 2) return knest(rows, inner, data);
    /* deeper: recurse one level at a time, keeping each finished list
       reachable from an outer list slot. */
    aval zero = a_mkdouble(0.0);
    aval *seed = (aval *)malloc((size_t)(rows ? rows : 1) * sizeof(aval));
    if (!seed) panicf("out of memory");
    for (uint64_t r = 0; r < rows; r++) seed[r] = zero;
    aval out = a_list_new(rows, seed);
    free(seed);
    AArr *outer = a_list_arr(out, "kernel_ops result");
    for (uint64_t r = 0; r < rows; r++)
        outer->items[r] = shape_wrap(dims + 1, ndims - 1, data + (size_t)r * (size_t)inner);
    return out;
}

static aval fill_shape(const char *name, uint64_t n, aval *argv, int mode) {
    /* zeros/ones take just a shape; full adds the fill value. */
    if (mode == 2) want_args(name, n, 2, 2);
    else want_args(name, n, 1, 1);
    uint64_t dims[8] = {0};
    uint64_t ndims = 0;
    uint64_t total = read_shape(name, argv[0], dims, &ndims);
    double value = 0.0;
    if (mode == 1) value = 1.0;
    else if (mode == 2) value = a_num_aval(argv[1], "kernel_ops.full expects a numeric value");
    double *data = (double *)malloc((size_t)(total ? total : 1) * sizeof(double));
    if (!data) panicf("out of memory");
    for (uint64_t i = 0; i < total; i++) data[i] = value;
    aval r = shape_wrap(dims, ndims, data);
    free(data);
    return r;
}

aval kernels_zeros(uint64_t n, aval *argv) { return fill_shape("kernel_ops.zeros", n, argv, 0); }
aval kernels_ones(uint64_t n, aval *argv) { return fill_shape("kernel_ops.ones", n, argv, 1); }
aval kernels_full(uint64_t n, aval *argv) { return fill_shape("kernel_ops.full", n, argv, 2); }

/* reshape(data, shape) -> nested array; the element count must match. */
aval kernels_reshape(uint64_t n, aval *argv) {
    want_args("kernel_ops.reshape", n, 2, 2);
    KVec a = kvec("kernel_ops.reshape", argv[0]);
    uint64_t dims[8] = {0};
    uint64_t ndims = 0;
    uint64_t total = read_shape("kernel_ops.reshape", argv[1], dims, &ndims);
    if (total != a.len)
        panicf("kernel_ops.reshape: cannot reshape %llu elements into %llu",
               (unsigned long long)a.len, (unsigned long long)total);
    aval r = shape_wrap(dims, ndims, a.p);
    kvec_free(&a);
    return r;
}

/* ------------------------------------------------------------------ */
/* normalizations                                                      */
/* ------------------------------------------------------------------ */

/* softmax(xs) -> [f64], max-subtracted for stability (same order as the
 * `softmax` builtin). */
aval kernels_softmax(uint64_t n, aval *argv) {
    return bi_linalg_softmax(n, argv);
}

/* softmax_rows(mat) -> [[f64]], one softmax per row. */
aval kernels_softmax_rows(uint64_t n, aval *argv) {
    want_args("kernel_ops.softmax_rows", n, 1, 1);
    KMat m = kmat("kernel_ops.softmax_rows", argv[0]);
    if (m.rows == 0 || m.cols == 0) panicf("kernel_ops.softmax_rows: empty matrix");
    double *out = (double *)malloc((size_t)(m.rows * m.cols) * sizeof(double));
    double *row = (double *)malloc((size_t)m.cols * sizeof(double));
    if (!out || !row) panicf("out of memory");
    for (uint64_t r = 0; r < m.rows; r++) {
        const double *src = m.data + (size_t)r * (size_t)m.cols;
        double *dst = out + (size_t)r * (size_t)m.cols;
        double top = src[0];
        for (uint64_t j = 1; j < m.cols; j++) if (src[j] > top) top = src[j];
        double total = 0.0;
        for (uint64_t j = 0; j < m.cols; j++) {
            row[j] = exp(src[j] - top);
            total += row[j];
        }
        for (uint64_t j = 0; j < m.cols; j++) dst[j] = row[j] / total;
    }
    aval r = knest(m.rows, m.cols, out);
    free(row);
    free(out);
    kmat_free(&m);
    return r;
}

/* log_softmax(xs) -> [f64]: x - max - log(sum(exp(x - max))), so the
 * normalization never underflows to log(0) for peaked inputs. */
aval kernels_log_softmax(uint64_t n, aval *argv) {
    want_args("kernel_ops.log_softmax", n, 1, 1);
    KVec a = kvec("kernel_ops.log_softmax", argv[0]);
    if (a.len == 0) panicf("kernel_ops.log_softmax: empty input");
    double top = a.p[0];
    for (uint64_t i = 1; i < a.len; i++) if (a.p[i] > top) top = a.p[i];
    double total = 0.0;
    for (uint64_t i = 0; i < a.len; i++) total += exp(a.p[i] - top);
    double lse = log(total);
    double *out = (double *)malloc((size_t)a.len * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = (a.p[i] - top) - lse;
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* rms_norm(xs, eps) -> xs / sqrt(mean(x^2) + eps). */
aval kernels_rms_norm(uint64_t n, aval *argv) {
    want_args("kernel_ops.rms_norm", n, 2, 2);
    KVec a = kvec("kernel_ops.rms_norm", argv[0]);
    if (a.len == 0) panicf("kernel_ops.rms_norm: empty input");
    double eps = a_num_aval(argv[1], "kernel_ops.rms_norm expects a numeric eps");
    double acc = 0.0;
    for (uint64_t i = 0; i < a.len; i++) acc = fma(a.p[i], a.p[i], acc);
    double inv = 1.0 / sqrt(acc / (double)a.len + eps);
    double *out = (double *)malloc((size_t)a.len * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = a.p[i] * inv;
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* layer_norm(xs, eps) -> (x - mean) / sqrt(var + eps), biased variance. */
aval kernels_layer_norm(uint64_t n, aval *argv) {
    want_args("kernel_ops.layer_norm", n, 2, 2);
    KVec a = kvec("kernel_ops.layer_norm", argv[0]);
    if (a.len == 0) panicf("kernel_ops.layer_norm: empty input");
    double eps = a_num_aval(argv[1], "kernel_ops.layer_norm expects a numeric eps");
    double mean = 0.0;
    for (uint64_t i = 0; i < a.len; i++) mean += a.p[i];
    mean /= (double)a.len;
    double acc = 0.0;
    for (uint64_t i = 0; i < a.len; i++) {
        double dv = a.p[i] - mean;
        acc = fma(dv, dv, acc);
    }
    double inv = 1.0 / sqrt(acc / (double)a.len + eps);
    double *out = (double *)malloc((size_t)a.len * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = (a.p[i] - mean) * inv;
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* layer_norm_rows(mat, eps) -> [[f64]], one layer-norm per row. */
aval kernels_layer_norm_rows(uint64_t n, aval *argv) {
    want_args("kernel_ops.layer_norm_rows", n, 2, 2);
    KMat m = kmat("kernel_ops.layer_norm_rows", argv[0]);
    if (m.rows == 0 || m.cols == 0) panicf("kernel_ops.layer_norm_rows: empty matrix");
    double eps = a_num_aval(argv[1], "kernel_ops.layer_norm_rows expects a numeric eps");
    double *out = (double *)malloc((size_t)(m.rows * m.cols) * sizeof(double));
    if (!out) panicf("out of memory");
    const double df = (double)m.cols;
    for (uint64_t r = 0; r < m.rows; r++) {
        const double *src = m.data + (size_t)r * (size_t)m.cols;
        double *dst = out + (size_t)r * (size_t)m.cols;
        double mean = 0.0;
        for (uint64_t j = 0; j < m.cols; j++) mean += src[j];
        mean /= df;
        double acc = 0.0;
        for (uint64_t j = 0; j < m.cols; j++) {
            double dv = src[j] - mean;
            acc = fma(dv, dv, acc);
        }
        double inv = 1.0 / sqrt(acc / df + eps);
        for (uint64_t j = 0; j < m.cols; j++) dst[j] = (src[j] - mean) * inv;
    }
    aval r = knest(m.rows, m.cols, out);
    free(out);
    kmat_free(&m);
    return r;
}

/* ------------------------------------------------------------------ */
/* attention                                                           */
/* ------------------------------------------------------------------ */

/* attention_scores(q, k) -> [f64] of length rows(k):
 * dot(q, k[r]) / sqrt(len(q)). */
aval kernels_attention_scores(uint64_t n, aval *argv) {
    want_args("kernel_ops.attention_scores", n, 2, 2);
    KVec q = kvec("kernel_ops.attention_scores", argv[0]);
    KMat k = kmat("kernel_ops.attention_scores", argv[1]);
    if (q.len == 0) panicf("kernel_ops.attention_scores: empty query");
    if (k.cols != q.len)
        panicf("kernel_ops.attention_scores: key width %llu does not match "
               "query length %llu",
               (unsigned long long)k.cols, (unsigned long long)q.len);
    const double scale = 1.0 / sqrt((double)q.len);
    double *out = (double *)malloc((size_t)(k.rows ? k.rows : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t r = 0; r < k.rows; r++) {
        const double *krow = k.data + (size_t)r * (size_t)k.cols;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        uint64_t t = 0;
        for (; t + 4 <= q.len; t += 4) {
            acc0 = fma(q.p[t], krow[t], acc0);
            acc1 = fma(q.p[t + 1], krow[t + 1], acc1);
            acc2 = fma(q.p[t + 2], krow[t + 2], acc2);
            acc3 = fma(q.p[t + 3], krow[t + 3], acc3);
        }
        for (; t < q.len; t++) acc0 = fma(q.p[t], krow[t], acc0);
        out[r] = ((acc0 + acc1) + (acc2 + acc3)) * scale;
    }
    aval r = f64_list(k.rows, out);
    free(out);
    kvec_free(&q);
    kmat_free(&k);
    return r;
}

/* attention(q, k, v) -> [f64] of length cols(v): single-query scaled
 * dot-product attention, fused in one pass exactly like the `attention`
 * builtin. */
aval kernels_attention(uint64_t n, aval *argv) {
    want_args("kernel_ops.attention", n, 3, 3);
    KVec q = kvec("kernel_ops.attention", argv[0]);
    KMat k = kmat("kernel_ops.attention", argv[1]);
    KMat v = kmat("kernel_ops.attention", argv[2]);
    if (q.len == 0) panicf("kernel_ops.attention: empty query");
    if (k.rows != v.rows)
        panicf("kernel_ops.attention: key rows %llu do not match value rows %llu",
               (unsigned long long)k.rows, (unsigned long long)v.rows);
    if (k.cols != q.len)
        panicf("kernel_ops.attention: key width %llu does not match query "
               "length %llu",
               (unsigned long long)k.cols, (unsigned long long)q.len);
    if (k.rows == 0) panicf("kernel_ops.attention: no keys");
    double *scores = (double *)malloc((size_t)k.rows * sizeof(double));
    double *out = (double *)malloc((size_t)(v.cols ? v.cols : 1) * sizeof(double));
    if (!scores || !out) panicf("out of memory");
    const double scale = 1.0 / sqrt((double)q.len);
    for (uint64_t r = 0; r < k.rows; r++) {
        const double *krow = k.data + (size_t)r * (size_t)k.cols;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        uint64_t t = 0;
        for (; t + 4 <= q.len; t += 4) {
            acc0 = fma(q.p[t], krow[t], acc0);
            acc1 = fma(q.p[t + 1], krow[t + 1], acc1);
            acc2 = fma(q.p[t + 2], krow[t + 2], acc2);
            acc3 = fma(q.p[t + 3], krow[t + 3], acc3);
        }
        for (; t < q.len; t++) acc0 = fma(q.p[t], krow[t], acc0);
        scores[r] = ((acc0 + acc1) + (acc2 + acc3)) * scale;
    }
    double top = scores[0];
    for (uint64_t r = 1; r < k.rows; r++) if (scores[r] > top) top = scores[r];
    double total = 0.0;
    for (uint64_t r = 0; r < k.rows; r++) {
        scores[r] = exp(scores[r] - top);
        total += scores[r];
    }
    for (uint64_t i = 0; i < v.cols; i++) out[i] = 0.0;
    for (uint64_t r = 0; r < k.rows; r++) {
        double w = scores[r] / total;
        const double *vrow = v.data + (size_t)r * (size_t)v.cols;
        for (uint64_t i = 0; i < v.cols; i++) out[i] = fma(w, vrow[i], out[i]);
    }
    aval r = f64_list(v.cols, out);
    free(scores);
    free(out);
    kvec_free(&q);
    kmat_free(&k);
    kmat_free(&v);
    return r;
}

/* ------------------------------------------------------------------ */
/* 1-D convolution / pooling                                           */
/* ------------------------------------------------------------------ */

/* conv1d(input, kernel, stride) -> [f64]: cross-correlation with no
 * padding, out_len = floor((in_len - k_len) / stride) + 1. */
aval kernels_conv1d(uint64_t n, aval *argv) {
    want_args("kernel_ops.conv1d", n, 3, 3);
    KVec x = kvec("kernel_ops.conv1d", argv[0]);
    KVec w = kvec("kernel_ops.conv1d", argv[1]);
    int64_t stride = a_int_full(argv[2]);
    if (stride <= 0) panicf("kernel_ops.conv1d: stride must be positive");
    if (w.len == 0) panicf("kernel_ops.conv1d: empty kernel");
    if (x.len < w.len) panicf("kernel_ops.conv1d: input shorter than kernel");
    uint64_t out_len = (x.len - w.len) / (uint64_t)stride + 1;
    double *out = (double *)malloc((size_t)out_len * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t o = 0; o < out_len; o++) {
        uint64_t base = o * (uint64_t)stride;
        double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
        uint64_t t = 0;
        for (; t + 4 <= w.len; t += 4) {
            acc0 = fma(x.p[base + t], w.p[t], acc0);
            acc1 = fma(x.p[base + t + 1], w.p[t + 1], acc1);
            acc2 = fma(x.p[base + t + 2], w.p[t + 2], acc2);
            acc3 = fma(x.p[base + t + 3], w.p[t + 3], acc3);
        }
        for (; t < w.len; t++) acc0 = fma(x.p[base + t], w.p[t], acc0);
        out[o] = (acc0 + acc1) + (acc2 + acc3);
    }
    aval r = f64_list(out_len, out);
    free(out);
    kvec_free(&x);
    kvec_free(&w);
    return r;
}

static uint64_t pool_out_len(const char *name, uint64_t len, int64_t size,
                             int64_t stride) {
    if (size <= 0) panicf("%s: size must be positive", name);
    if (stride <= 0) panicf("%s: stride must be positive", name);
    if (len < (uint64_t)size) panicf("%s: input shorter than window", name);
    return (len - (uint64_t)size) / (uint64_t)stride + 1;
}

/* max_pool1d(input, size, stride) -> [f64]. */
aval kernels_max_pool1d(uint64_t n, aval *argv) {
    want_args("kernel_ops.max_pool1d", n, 3, 3);
    KVec x = kvec("kernel_ops.max_pool1d", argv[0]);
    int64_t size = a_int_full(argv[1]);
    int64_t stride = a_int_full(argv[2]);
    uint64_t out_len = pool_out_len("kernel_ops.max_pool1d", x.len, size, stride);
    double *out = (double *)malloc((size_t)out_len * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t o = 0; o < out_len; o++) {
        uint64_t base = o * (uint64_t)stride;
        double best = x.p[base];
        for (int64_t t = 1; t < size; t++) {
            double v = x.p[base + (uint64_t)t];
            if (v > best) best = v;
        }
        out[o] = best;
    }
    aval r = f64_list(out_len, out);
    free(out);
    kvec_free(&x);
    return r;
}

/* avg_pool1d(input, size, stride) -> [f64]. */
aval kernels_avg_pool1d(uint64_t n, aval *argv) {
    want_args("kernel_ops.avg_pool1d", n, 3, 3);
    KVec x = kvec("kernel_ops.avg_pool1d", argv[0]);
    int64_t size = a_int_full(argv[1]);
    int64_t stride = a_int_full(argv[2]);
    uint64_t out_len = pool_out_len("kernel_ops.avg_pool1d", x.len, size, stride);
    double *out = (double *)malloc((size_t)out_len * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t o = 0; o < out_len; o++) {
        uint64_t base = o * (uint64_t)stride;
        double acc = 0.0;
        for (int64_t t = 0; t < size; t++) acc += x.p[base + (uint64_t)t];
        out[o] = acc / (double)size;
    }
    aval r = f64_list(out_len, out);
    free(out);
    kvec_free(&x);
    return r;
}

/* ------------------------------------------------------------------ */
/* symmetric int8 quantization                                         */
/* ------------------------------------------------------------------ */

/* quantize_int8(xs, scale) -> [i64]: round(clamp(x / scale, -127, 127)). */
aval kernels_quantize_int8(uint64_t n, aval *argv) {
    want_args("kernel_ops.quantize_int8", n, 2, 2);
    KVec a = kvec("kernel_ops.quantize_int8", argv[0]);
    double scale = a_num_aval(argv[1], "kernel_ops.quantize_int8 expects a numeric scale");
    if (!(scale > 0.0)) panicf("kernel_ops.quantize_int8: scale must be positive");
    int64_t *out = (int64_t *)malloc((size_t)(a.len ? a.len : 1) * sizeof(int64_t));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) {
        double q = round(a.p[i] / scale);
        if (q < -127.0) q = -127.0;
        if (q > 127.0) q = 127.0;
        out[i] = (int64_t)q;
    }
    aval r = a_list_take_i64(out, a.len);
    kvec_free(&a);
    return r;
}

/* dequantize_int8(xs, scale) -> [f64]: x * scale. */
aval kernels_dequantize_int8(uint64_t n, aval *argv) {
    want_args("kernel_ops.dequantize_int8", n, 2, 2);
    KVec a = kvec("kernel_ops.dequantize_int8", argv[0]);
    double scale = a_num_aval(argv[1], "kernel_ops.dequantize_int8 expects a numeric scale");
    if (!(scale > 0.0)) panicf("kernel_ops.dequantize_int8: scale must be positive");
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = a.p[i] * scale;
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* ------------------------------------------------------------------ */
/* fused linear layer + transposed products                            */
/* ------------------------------------------------------------------ */

/* linear(x, w, b) -> [[f64]]: x is (m, in), w is (out, in), b is (out,) or
 * None. out[i][j] = b[j] + sum_t x[i][t] * w[j][t] — one pass, no
 * transposed copy of the weights (torch F.linear layout). */
aval kernels_linear(uint64_t n, aval *argv) {
    want_args("kernel_ops.linear", n, 2, 3);
    KMat x = kmat("kernel_ops.linear", argv[0]);
    KMat w = kmat("kernel_ops.linear", argv[1]);
    if (x.cols != w.cols)
        panicf("kernel_ops.linear: input width %llu does not match weight "
               "width %llu",
               (unsigned long long)x.cols, (unsigned long long)w.cols);
    double *bias = NULL;
    if (n == 3 && !a_is_none(argv[2])) {
        KVec b = kvec("kernel_ops.linear", argv[2]);
        if (b.len != w.rows)
            panicf("kernel_ops.linear: bias length %llu does not match %llu rows",
                   (unsigned long long)b.len, (unsigned long long)w.rows);
        bias = (double *)malloc((size_t)(b.len ? b.len : 1) * sizeof(double));
        if (!bias) panicf("out of memory");
        memcpy(bias, b.p, (size_t)b.len * sizeof(double));
        kvec_free(&b);
    }
    double *out = (double *)malloc((size_t)(x.rows && w.rows ? x.rows * w.rows : 1) *
                                   sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < x.rows; i++) {
        const double *xrow = x.data + (size_t)i * (size_t)x.cols;
        for (uint64_t j = 0; j < w.rows; j++) {
            const double *wrow = w.data + (size_t)j * (size_t)w.cols;
            double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
            uint64_t t = 0;
            for (; t + 4 <= x.cols; t += 4) {
                acc0 = fma(xrow[t], wrow[t], acc0);
                acc1 = fma(xrow[t + 1], wrow[t + 1], acc1);
                acc2 = fma(xrow[t + 2], wrow[t + 2], acc2);
                acc3 = fma(xrow[t + 3], wrow[t + 3], acc3);
            }
            for (; t < x.cols; t++) acc0 = fma(xrow[t], wrow[t], acc0);
            double v = (acc0 + acc1) + (acc2 + acc3);
            out[(size_t)i * (size_t)w.rows + j] = bias ? v + bias[j] : v;
        }
    }
    aval r = knest(x.rows, w.rows, out);
    free(bias);
    free(out);
    kmat_free(&x);
    kmat_free(&w);
    return r;
}

/* matmul_nt(a, b) -> a @ b^T, shapes (m, k) x (n, k) -> (m, n). */
aval kernels_matmul_nt(uint64_t n, aval *argv) {
    want_args("kernel_ops.matmul_nt", n, 2, 2);
    KMat a = kmat("kernel_ops.matmul_nt", argv[0]);
    KMat b = kmat("kernel_ops.matmul_nt", argv[1]);
    if (a.cols != b.cols)
        panicf("kernel_ops.matmul_nt: inner dimensions differ (%llu vs %llu)",
               (unsigned long long)a.cols, (unsigned long long)b.cols);
    double *out = (double *)malloc((size_t)(a.rows && b.rows ? a.rows * b.rows : 1) *
                                   sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.rows; i++) {
        const double *arow = a.data + (size_t)i * (size_t)a.cols;
        for (uint64_t j = 0; j < b.rows; j++) {
            const double *brow = b.data + (size_t)j * (size_t)b.cols;
            double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0, acc3 = 0.0;
            uint64_t t = 0;
            for (; t + 4 <= a.cols; t += 4) {
                acc0 = fma(arow[t], brow[t], acc0);
                acc1 = fma(arow[t + 1], brow[t + 1], acc1);
                acc2 = fma(arow[t + 2], brow[t + 2], acc2);
                acc3 = fma(arow[t + 3], brow[t + 3], acc3);
            }
            for (; t < a.cols; t++) acc0 = fma(arow[t], brow[t], acc0);
            out[(size_t)i * (size_t)b.rows + j] = (acc0 + acc1) + (acc2 + acc3);
        }
    }
    aval r = knest(a.rows, b.rows, out);
    free(out);
    kmat_free(&a);
    kmat_free(&b);
    return r;
}

/* matmul_tn(a, b) -> a^T @ b, shapes (k, m) x (k, n) -> (m, n). */
aval kernels_matmul_tn(uint64_t n, aval *argv) {
    want_args("kernel_ops.matmul_tn", n, 2, 2);
    KMat a = kmat("kernel_ops.matmul_tn", argv[0]);
    KMat b = kmat("kernel_ops.matmul_tn", argv[1]);
    if (a.rows != b.rows)
        panicf("kernel_ops.matmul_tn: contraction length differs (%llu vs %llu)",
               (unsigned long long)a.rows, (unsigned long long)b.rows);
    double *out = (double *)malloc((size_t)(a.cols && b.cols ? a.cols * b.cols : 1) *
                                   sizeof(double));
    if (!out) panicf("out of memory");
    memset(out, 0, (size_t)(a.cols * b.cols) * sizeof(double));
    /* ikj: walk the contraction index once, streaming both operands. */
    for (uint64_t t = 0; t < a.rows; t++) {
        const double *arow = a.data + (size_t)t * (size_t)a.cols;
        const double *brow = b.data + (size_t)t * (size_t)b.cols;
        for (uint64_t i = 0; i < a.cols; i++) {
            double av = arow[i];
            double *orow = out + (size_t)i * (size_t)b.cols;
            for (uint64_t j = 0; j < b.cols; j++) orow[j] = fma(av, brow[j], orow[j]);
        }
    }
    aval r = knest(a.cols, b.cols, out);
    free(out);
    kmat_free(&a);
    kmat_free(&b);
    return r;
}

/* colsum(mat) -> [f64]: sum of each column (a linear layer's bias
 * gradient). */
aval kernels_colsum(uint64_t n, aval *argv) {
    want_args("kernel_ops.colsum", n, 1, 1);
    KMat m = kmat("kernel_ops.colsum", argv[0]);
    double *out = (double *)malloc((size_t)(m.cols ? m.cols : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t j = 0; j < m.cols; j++) out[j] = 0.0;
    for (uint64_t i = 0; i < m.rows; i++) {
        const double *row = m.data + (size_t)i * (size_t)m.cols;
        for (uint64_t j = 0; j < m.cols; j++) out[j] += row[j];
    }
    aval r = f64_list(m.cols, out);
    free(out);
    kmat_free(&m);
    return r;
}

/* ------------------------------------------------------------------ */
/* low-precision dtype rounding (f32 / bf16 / f16)                     */
/* ------------------------------------------------------------------ */

enum { KD_F64 = 0, KD_F32 = 1, KD_BF16 = 2, KD_F16 = 3 };

/* dtype argument: an int 0..3 or one of the names 'f64'/'f32'/'bf16'/'f16'. */
static int parse_dtype(const char *name, aval v) {
    AObj *o = obj_of(v);
    if (o && (o->type == T_STR)) {
        const char *s = str_data(v, NULL);
        if (s) {
            if (!strcmp(s, "f64") || !strcmp(s, "double")) return KD_F64;
            if (!strcmp(s, "f32") || !strcmp(s, "float")) return KD_F32;
            if (!strcmp(s, "bf16") || !strcmp(s, "bfloat16")) return KD_BF16;
            if (!strcmp(s, "f16") || !strcmp(s, "half")) return KD_F16;
        }
        panicf("%s: unknown dtype", name);
    }
    int64_t d = a_int_full(v);
    if (d < 0 || d > 3) panicf("%s: dtype must be 0..3 or a dtype name", name);
    return (int)d;
}

/* IEEE binary16 encode (round-to-nearest-even), inf/nan preserving. */
static uint16_t f16_bits(double d) {
    float fd = (float)d;
    uint32_t f;
    memcpy(&f, &fd, 4);
    const uint32_t sign = (f >> 16) & 0x8000u;
    const int32_t fexp = (int32_t)((f >> 23) & 0xFFu);
    const uint32_t mant = f & 0x7FFFFFu;
    if (fexp == 0xFF)                       /* inf / nan */
        return (uint16_t)(sign | 0x7C00u | (mant ? 0x200u : 0u));
    int32_t exp = fexp - 127 + 15;
    if (exp >= 0x1F) return (uint16_t)(sign | 0x7C00u);   /* overflow -> inf */
    if (exp == 0) {                         /* may be subnormal in f16 */
        uint32_t m = mant | 0x800000u;
        uint32_t base = m >> 14;
        uint32_t rem = m & 0x3FFFu;
        if (rem > 0x2000u || (rem == 0x2000u && (base & 1u))) base++;
        return (uint16_t)(sign | base);
    }
    if (exp < 0) {                          /* f16 subnormal */
        int32_t shift = 14 - exp;
        if (shift > 24) return (uint16_t)sign;
        uint32_t m = mant | 0x800000u;
        uint32_t base = m >> shift;
        uint32_t rem = m & ((1u << shift) - 1u);
        uint32_t halfway = 1u << (shift - 1);
        if (rem > halfway || (rem == halfway && (base & 1u))) base++;
        return (uint16_t)(sign | base);
    }
    uint32_t h = (uint32_t)exp << 10;
    uint32_t hm = mant >> 13;
    uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (hm & 1u))) {
        hm++;
        if (hm == 0x400u) {                  /* mantissa carried into exponent */
            hm = 0;
            h += 0x400u;
            if (h >= 0x7C00u) return (uint16_t)(sign | 0x7C00u);
        }
    }
    return (uint16_t)(sign | h | hm);
}

static double f16_to_double(uint16_t h) {
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    double v;
    if (exp == 0x1F) v = mant ? NAN : HUGE_VAL;
    else if (exp == 0) v = (double)mant * ldexp(1.0, -24);
    else v = ((double)(mant | 0x400u)) * ldexp(1.0, (int)exp - 25);
    return (h & 0x8000u) ? -v : v;
}

static double bf16_round(double d);

/* bf16 is the top 16 bits of the f32 encoding, so bits are a truncation
 * after the same round-to-nearest-even step bf16_round applies. */
static uint16_t bf16_bits(double d) {
    float fd = (float)bf16_round(d);
    uint32_t u;
    memcpy(&u, &fd, 4);
    return (uint16_t)(u >> 16);
}

static double bf16_round(double d) {
    float fd = (float)d;
    uint32_t u;
    memcpy(&u, &fd, 4);
    if ((u & 0x7F800000u) == 0x7F800000u) return (double)fd;   /* inf / nan */
    u += 0x7FFFu + ((u >> 16) & 1u);      /* round-to-nearest-even at bit 16 */
    u &= 0xFFFF0000u;
    memcpy(&fd, &u, 4);
    return (double)fd;
}

static double dt_round_one(int dtype, double d) {
    switch (dtype) {
        case KD_F32: return (double)(float)d;
        case KD_BF16: return bf16_round(d);
        case KD_F16: return f16_to_double(f16_bits(d));
        default: return d;
    }
}

/* dt_round(x, dtype) -> f64: x rounded to the given low-precision dtype. */
aval kernels_dt_round(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_round", n, 2, 2);
    double x = a_num_aval(argv[0], "kernel_ops.dt_round expects a number");
    return mkdouble(dt_round_one(parse_dtype("kernel_ops.dt_round", argv[1]), x));
}

/* dt_round_arr(xs, dtype) -> [f64]. */
aval kernels_dt_round_arr(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_round_arr", n, 2, 2);
    KVec a = kvec("kernel_ops.dt_round_arr", argv[0]);
    int dtype = parse_dtype("kernel_ops.dt_round_arr", argv[1]);
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) out[i] = dt_round_one(dtype, a.p[i]);
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

/* dt_bits(x, dtype) -> i64: packed bit pattern of x in dtype. */
aval kernels_dt_bits(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_bits", n, 2, 2);
    double x = a_num_aval(argv[0], "kernel_ops.dt_bits expects a number");
    int dtype = parse_dtype("kernel_ops.dt_bits", argv[1]);
    switch (dtype) {
        case KD_F32: {
            float f = (float)x;
            uint32_t u;
            memcpy(&u, &f, 4);
            return mkint_full((int64_t)u);
        }
        case KD_BF16:
        case KD_F16: {
            uint16_t h = dtype == KD_F16 ? f16_bits(x) : bf16_bits(x);
            return mkint_full((int64_t)h);
        }
        default: {
            uint64_t u;
            memcpy(&u, &x, 8);
            return mkint_full((int64_t)u);
        }
    }
}

/* dt_bits_arr(xs, dtype) -> [i64]. */
aval kernels_dt_bits_arr(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_bits_arr", n, 2, 2);
    KVec a = kvec("kernel_ops.dt_bits_arr", argv[0]);
    int dtype = parse_dtype("kernel_ops.dt_bits_arr", argv[1]);
    int64_t *out = (int64_t *)malloc((size_t)(a.len ? a.len : 1) * sizeof(int64_t));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) {
        double x = a.p[i];
        if (dtype == KD_F32) {
            float f = (float)x;
            uint32_t u;
            memcpy(&u, &f, 4);
            out[i] = (int64_t)u;
        } else if (dtype == KD_F16) {
            out[i] = (int64_t)f16_bits(x);
        } else if (dtype == KD_BF16) {
            out[i] = (int64_t)bf16_bits(x);
        } else {
            uint64_t u;
            memcpy(&u, &x, 8);
            out[i] = (int64_t)u;
        }
    }
    aval r = a_list_take_i64(out, a.len);
    kvec_free(&a);
    return r;
}

/* dt_from_bits(bits, dtype) -> f64. */
aval kernels_dt_from_bits(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_from_bits", n, 2, 2);
    int64_t bits = a_int_full(argv[0]);
    int dtype = parse_dtype("kernel_ops.dt_from_bits", argv[1]);
    switch (dtype) {
        case KD_F32: {
            uint32_t u = (uint32_t)(uint64_t)bits;
            float f;
            memcpy(&f, &u, 4);
            return mkdouble((double)f);
        }
        case KD_F16:
            return mkdouble(f16_to_double((uint16_t)(uint64_t)bits));
        case KD_BF16: {
            uint32_t u = (uint32_t)((uint64_t)bits & 0xFFFFu) << 16;
            float f;
            memcpy(&f, &u, 4);
            return mkdouble((double)f);
        }
        default: {
            uint64_t u = (uint64_t)bits;
            double d;
            memcpy(&d, &u, 8);
            return mkdouble(d);
        }
    }
}

/* dt_from_bits_arr(bits, dtype) -> [f64]. */
aval kernels_dt_from_bits_arr(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_from_bits_arr", n, 2, 2);
    KVec a = kvec("kernel_ops.dt_from_bits_arr", argv[0]);
    int dtype = parse_dtype("kernel_ops.dt_from_bits_arr", argv[1]);
    double *out = (double *)malloc((size_t)(a.len ? a.len : 1) * sizeof(double));
    if (!out) panicf("out of memory");
    for (uint64_t i = 0; i < a.len; i++) {
        int64_t bits = (int64_t)a.p[i];
        if (dtype == KD_F32) {
            uint32_t u = (uint32_t)(uint64_t)bits;
            float f;
            memcpy(&f, &u, 4);
            out[i] = (double)f;
        } else if (dtype == KD_F16) {
            out[i] = f16_to_double((uint16_t)(uint64_t)bits);
        } else if (dtype == KD_BF16) {
            uint32_t u = (uint32_t)((uint64_t)bits & 0xFFFFu) << 16;
            float f;
            memcpy(&f, &u, 4);
            out[i] = (double)f;
        } else {
            uint64_t u = (uint64_t)bits;
            double d;
            memcpy(&d, &u, 8);
            out[i] = d;
        }
    }
    aval r = f64_list(a.len, out);
    free(out);
    kvec_free(&a);
    return r;
}

static const char *dt_name_cstr(int dtype) {
    switch (dtype) {
        case KD_F32: return "f32";
        case KD_BF16: return "bf16";
        case KD_F16: return "f16";
        default: return "f64";
    }
}

/* dt_name(dtype) -> str. */
aval kernels_dt_name(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_name", n, 1, 1);
    const char *s = dt_name_cstr(parse_dtype("kernel_ops.dt_name", argv[0]));
    return a_str_new(s, (uint64_t)strlen(s));
}

/* dt_itemsize(dtype) -> i64: packed width in bytes. */
aval kernels_dt_itemsize(uint64_t n, aval *argv) {
    want_args("kernel_ops.dt_itemsize", n, 1, 1);
    switch (parse_dtype("kernel_ops.dt_itemsize", argv[0])) {
        case KD_F32: return mkint_full(4);
        case KD_BF16:
        case KD_F16: return mkint_full(2);
        default: return mkint_full(8);
    }
}
