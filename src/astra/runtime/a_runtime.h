/* Astra A runtime: value model + public runtime API.
 *
 * Every A value is a 64-bit NaN-boxed word (aval):
 *
 *   - "plain" doubles: any bit pattern whose top 16 bits are NOT 0xFFFF
 *     (this includes all normal doubles; only negative-NaN payloads collide,
 *     which A arithmetic never produces).
 *   - tagged values:   top 16 bits == 0xFFFF. The low 48 bits (payload) are:
 *        payload & 1        -> inline integer (47-bit signed, payload>>1)
 *        payload & 0xF == 0 -> pointer to a heap object (16-byte aligned)
 *        otherwise          -> small constants (A_NONE/A_FALSE/A_TRUE)
 *
 * Heap objects share a 16-byte header:
 *   struct AObj { uint32_t type; uint32_t len; uint64_t cap; }
 * followed by type-specific payload. Object types are internal to
 * a_runtime.c; generated code never inspects them.
 *
 * Functions: every A function (declaration or lambda) is emitted with the
 * uniform signature  aval f(aval *argv)  where argv[0] is the closure env
 * (A_NONE for plain functions) and argv[1..n] are the parameters.
 * Builtins are FNON objects flagged builtin; a_call dispatches them to host
 * functions of signature  aval (*)(uint64_t n, aval *argv).
 */
#ifndef ASTRA_A_RUNTIME_H
#define ASTRA_A_RUNTIME_H

#include <stdint.h>
#include <stddef.h>
#ifndef INT64_MAX
#define INT64_MAX 0x7fffffffffffffffLL
#endif
#ifndef INT64_MIN
#define INT64_MIN (-INT64_MAX-1LL)
#endif

typedef uint64_t aval;
typedef aval (*a_builtin_fn)(uint64_t n, aval *argv);

#define A_TAG        0xFFFF000000000000ULL
#define A_TAG_MASK   0xFFFF000000000000ULL
#define A_PAYLOAD(v) ((v) & 0x0000FFFFFFFFFFFFULL)
#define A_IS_TAGGED(v) ((((v) & A_TAG_MASK) == A_TAG))

/* small constants: even payloads with a nonzero low nibble (never a pointer,
 * never an inline int which requires bit0 == 1) */
#define A_NONE   (A_TAG | 0x2ULL)
#define A_FALSE  (A_TAG | 0x4ULL)
#define A_TRUE   (A_TAG | 0x6ULL)
/* stream constants for the `stdout`/`stderr` builtins (print file= kwarg).
 * Same small-constant encoding as above: even payload, nonzero low nibble,
 * so they are never pointers or inline ints. */
#define A_STDOUT (A_TAG | 0x8ULL)
#define A_STDERR (A_TAG | 0xAULL)

/* inline int: 47-bit signed payload (payload>>1, sign-extended from bit 46) */
static inline aval a_mkint(int64_t i) {
    uint64_t p = (((uint64_t)i) << 1) | 1ULL;
    return A_TAG | (p & 0x0000FFFFFFFFFFFFULL);
}
static inline int a_is_int(aval v) { return A_IS_TAGGED(v) && (v & 1ULL); }
static inline int64_t a_int_val(aval v) {
    uint64_t p = A_PAYLOAD(v) >> 1;
    int64_t r = (int64_t)p;
    if (r & (1LL << 46)) r |= ~((1LL << 47) - 1);
    return r;
}
static inline aval a_mkdouble(double d) {
    union { double d; uint64_t u; } c;
    c.d = d;
    return c.u; /* may collide with tag space only for negative NaN payloads */
}
static inline int a_is_double(aval v) { return !A_IS_TAGGED(v); }
static inline double a_double_val(aval v) {
    union { uint64_t u; double d; } c;
    c.u = v;
    return c.d;
}
static inline int a_is_ptr(aval v) {
    return A_IS_TAGGED(v) && (A_PAYLOAD(v) & 0xFULL) == 0 && A_PAYLOAD(v) != 0;
}
static inline int a_is_none(aval v) { return v == A_NONE; }

/* inline char: the whole code point lives in the payload, so an indexed
 * character is a value in a register instead of a heap object. The low
 * nibble 0xC keeps it disjoint from every other tagged encoding: pointers
 * need nibble 0, inline ints keep bit0 set, and the small constants above
 * use 0x2/0x4/0x6/0x8/0xA. A char is therefore never equal to an int, so
 * `'a' == 97` stays false (K_CHAR vs K_INT) exactly as it is today. */
#define A_CHAR_TAG (A_TAG | 0xCULL)
static inline aval a_mkchar(uint32_t cp) {
    return A_CHAR_TAG | ((uint64_t)cp << 4);
}
static inline int a_is_char(aval v) {
    return A_IS_TAGGED(v) && (A_PAYLOAD(v) & 0xFULL) == 0xCULL;
}
static inline uint32_t a_char_cp(aval v) {
    return (uint32_t)(A_PAYLOAD(v) >> 4);
}

/* builtin function ids (order is ABI: sema/codegen reference these) */
enum {
    A_BI_PRINT = 0, A_BI_EPRINT, A_BI_LEN, A_BI_STR, A_BI_INT, A_BI_FLOAT,
    A_BI_BOOL, A_BI_ABS, A_BI_MIN, A_BI_MAX, A_BI_SUM, A_BI_POW,
    A_BI_SQRT, A_BI_SIN, A_BI_COS, A_BI_TAN, A_BI_ASIN, A_BI_ACOS, A_BI_ATAN,
    A_BI_EXP, A_BI_LOG, A_BI_FLOOR, A_BI_CEIL, A_BI_ROUND, A_BI_TRUNC,
    A_BI_RANDOM, A_BI_RANDOM_INT, A_BI_RANGE, A_BI_SET, A_BI_TUPLE,
    A_BI_LIST, A_BI_DICT, A_BI_MAP, A_BI_FILTER, A_BI_ANY, A_BI_ALL,
    A_BI_SOME, A_BI_OK, A_BI_ERR, A_BI_PANIC, A_BI_ASSERT, A_BI_ASSERT_EQ,
    A_BI_INPUT, A_BI_READ_FILE, A_BI_WRITE_FILE, A_BI_APPEND_FILE,
    A_BI_FILE_EXISTS, A_BI_LIST_DIR, A_BI_REMOVE_FILE, A_BI_CREATE_DIR,
    A_BI_REMOVE_DIR, A_BI_RENAME, A_BI_CURRENT_DIR, A_BI_REPR, A_BI_TYPE,
    A_BI_ISINSTANCE, A_BI_JOIN, A_BI_SORTED, A_BI_REVERSED, A_BI_ENUMERATE,
    A_BI_ZIP, A_BI_REDUCE, A_BI_LOG2, A_BI_LOG10, A_BI_ATAN2, A_BI_FLUSH,
    A_BI_I8, A_BI_I16, A_BI_I32, A_BI_U8, A_BI_U16, A_BI_U32, A_BI_F32,
    /* LLVM-style intrinsics: bit ops (ctz/clz/popcount/bswap/rotl/rotr),
       float ops (fma/fabs/copysign), integer min/max (smin/smax/umin/umax),
       overflowing arithmetic, and branch-hint expect/likely/unlikely. */
    A_BI_CTZ, A_BI_CLZ, A_BI_POPCOUNT, A_BI_BSWAP, A_BI_ROTL, A_BI_ROTR,
    A_BI_FMA, A_BI_FABS, A_BI_COPYSIGN,
    A_BI_SMIN, A_BI_SMAX, A_BI_UMIN, A_BI_UMAX,
    A_BI_SADD_OVF, A_BI_SSUB_OVF, A_BI_SMUL_OVF,
    A_BI_UADD_OVF, A_BI_USUB_OVF, A_BI_UMUL_OVF,
    A_BI_EXPECT, A_BI_LIKELY, A_BI_UNLIKELY,
    /* native-module members with no core builtin equivalent */
    A_BI_ENV_GET,
    /* time module */
    A_BI_TIME_NOW, A_BI_TIME_SLEEP,
    /* terminal module (POSIX only) */
    A_BI_TERMINAL_ISATTY, A_BI_TERMINAL_RAW_MODE, A_BI_TERMINAL_READ_CHAR,
    A_BI_TERMINAL_READ_CHAR_MS, A_BI_TERMINAL_WRITE, A_BI_TERMINAL_FLUSH,
    A_BI_TERMINAL_SIZE, A_BI_TERMINAL_HOME,
    /* repl.eval: evaluate A source through the `a` toolchain (A_REPL_DEPTH
       guards against nested evaluation; A_A_BIN locates the driver). */
    A_BI_REPL_EVAL,
    /* json module: JSON text <-> aval values (dict/list/str/num/bool/none) */
    A_BI_JSON_PARSE, A_BI_JSON_STRINGIFY, A_BI_JSON_PRETTY, A_BI_JSON_IS_VALID,
    A_BI_JSON_GET, A_BI_JSON_AT, A_BI_JSON_LEN, A_BI_JSON_HAS, A_BI_JSON_KEYS,
    A_BI_JSON_TYPE, A_BI_JSON_AS_STR, A_BI_JSON_AS_INT, A_BI_JSON_AS_FLOAT,
    A_BI_JSON_AS_BOOL, A_BI_JSON_AS_ARRAY, A_BI_JSON_AS_MAP,
    /* repl.quiet: suppress print/eprint output (used to replay session
       history silently inside repl.eval'd code). */
    A_BI_REPL_QUIET,
    /* binary module: tagged-value <-> byte-array codec */
    A_BI_BINARY_ENCODE, A_BI_BINARY_DECODE,
    /* log module: leveled logging with optional JSON fields */
    A_BI_LOG_SET_LEVEL, A_BI_LOG_SET_JSON,
    A_BI_LOG_DEBUG, A_BI_LOG_INFO, A_BI_LOG_WARN, A_BI_LOG_ERROR,
    /* metrics module: counters/gauges/histograms + text render */
    A_BI_METRICS_COUNTER, A_BI_METRICS_GAUGE, A_BI_METRICS_HISTOGRAM,
    A_BI_METRICS_RENDER, A_BI_METRICS_RESET,
    /* trace module: in-process span tracking */
    A_BI_TRACE_START, A_BI_TRACE_END, A_BI_TRACE_CURRENT,
    A_BI_TRACE_SET_ATTRIBUTE, A_BI_TRACE_ADD_EVENT,
    A_BI_TRACE_INJECT, A_BI_TRACE_EXTRACT, A_BI_TRACE_SPANS,
    A_BI_TRACE_RESET,
    /* net module: name resolution + TLS availability probe */
    A_BI_NET_RESOLVE, A_BI_NET_TLS_AVAILABLE,
    /* arena module: bump/pool allocators */
    A_BI_ARENA_NEW, A_BI_ARENA_POOL, A_BI_ARENA_REGION,
    A_BI_ARENA_ALLOC, A_BI_ARENA_RELEASE, A_BI_ARENA_RESET,
    A_BI_ARENA_USED, A_BI_ARENA_TOTAL,
    /* unsafe module: raw-ish container/memory access */
    A_BI_UNSAFE_GET, A_BI_UNSAFE_SET, A_BI_UNSAFE_ADDRESS_OF,
    A_BI_UNSAFE_LOAD, A_BI_UNSAFE_STORE, A_BI_UNSAFE_OFFSET,
    /* python interop: argv = [module:str, member:str, args...] */
    A_BI_PY_CALL,
    /* python interop: zero-copy buffer-protocol view over a PyObject */
    A_BI_PY_BUFFER,
    A_BI_PY_IMPORT_MODULE,
    A_BI_PY_TRY_IMPORT_MODULE,
    A_BI_PY_GETATTR,
    A_BI_PY_TRY_GETATTR,
    A_BI_PY_SETATTR,
    A_BI_PY_HASATTR,
    A_BI_PY_DELATTR,
    A_BI_PY_GETITEM,
    A_BI_PY_SETITEM,
    A_BI_PY_DELITEM,
    A_BI_PY_CALL_OBJ,
    A_BI_PY_TRY_CALL_OBJ,
    A_BI_PY_CALL_METHOD,
    A_BI_PY_TRY_CALL_METHOD,
    A_BI_PY_IS_PYOBJECT,
    A_BI_PY_STR,
    A_BI_PY_REPR,
    A_BI_PY_LEN,
    A_BI_PY_CONTAINS,
    A_BI_PY_TRUTHY,
    A_BI_PY_TYPE,
    A_BI_PY_BUFFER_INFO,
    A_BI_JSON_SET, A_BI_JSON_DELETE,
    A_BI_STRUCT_NAME, A_BI_STRUCT_METHODS,
    A_BI_FN_SIGNATURE, A_BI_FN_DOC,
    A_BI_FILE_SIZE,
    A_BI_LINALG_DOT, A_BI_LINALG_MATVEC, A_BI_LINALG_MATVEC_T,
    A_BI_NET_TCP_CONNECT, A_BI_NET_SEND, A_BI_NET_RECV, A_BI_NET_CLOSE,
    A_BI_NET_SET_TIMEOUT, A_BI_NET_LOCAL_PORT, A_BI_NET_TLS_CONNECT,
    A_BI_NET_RECV_STATUS,
    /* fs module: binary-safe file IO */
    A_BI_READ_BYTES, A_BI_WRITE_BYTES,
    A_BI_NET_TCP_LISTEN, A_BI_NET_ACCEPT, A_BI_NET_SET_NONBLOCKING, A_BI_NET_POLL,
    A_BI_NET_UDP_SOCKET, A_BI_NET_UDP_BIND, A_BI_NET_UDP_SEND, A_BI_NET_UDP_RECV,
    A_BI_NET_SEND_BYTES, A_BI_NET_RECV_BYTES, A_BI_NET_TLS_WRAP, A_BI_NET_INFLATE_BYTES,
    A_BI_NET_INFLATE_AVAILABLE,
    /* ML kernels (appended at the end so existing builtin ids stay stable) */
    A_BI_LINALG_MATMUL, A_BI_LINALG_SOFTMAX, A_BI_LINALG_ATTENTION,
    A_BI_BYTES_DECODE_UTF8, A_BI_STR_ENCODE_UTF8,
    A_BI_NET_RECV_EXACT,
    A_BI_NET_RECV_BODY, A_BI_NET_RECV_BODY_ALL,
    A_BI_BYTES_NEW, A_BI_BYTES_APPEND, A_BI_BYTES_TO_STR,
    A_BI_NET_RECV_BUF, A_BI_NET_RECV_BUF_ALL,
    /* ownership builtins (appended so existing builtin ids stay stable) */
    A_BI_MOVE, A_BI_BORROW, A_BI_BORROW_MUT, A_BI_COPY,
    /* os module: process identity, stat, permissions, links, env, misc */
    A_BI_OS_CHDIR, A_BI_OS_GETPID, A_BI_OS_GETPPID, A_BI_OS_GETUID,
    A_BI_OS_GETEUID, A_BI_OS_GETGID, A_BI_OS_GETEGID, A_BI_OS_GETLOGIN,
    A_BI_OS_CPU_COUNT, A_BI_OS_UNAME, A_BI_OS_STAT, A_BI_OS_LSTAT,
    A_BI_OS_ACCESS, A_BI_OS_CHMOD, A_BI_OS_SYMLINK, A_BI_OS_LINK,
    A_BI_OS_READLINK, A_BI_OS_UTIME, A_BI_OS_MKDIR, A_BI_OS_RMDIR,
    A_BI_OS_TRUNCATE, A_BI_OS_ENVIRON, A_BI_OS_SETENV,
    A_BI_OS_UNSETENV, A_BI_OS_SYSTEM, A_BI_OS_URANDOM, A_BI_OS_GETENV,
    /* os system-level extensions (appended so existing ids stay stable) */
    A_BI_OS_GETLOADAVG, A_BI_OS_GETHOSTNAME, A_BI_OS_UMASK,
    A_BI_OS_GETPAGESIZE, A_BI_OS_CHOWN, A_BI_OS_ISMOUNT,
    A_BI_OS_DISK_USAGE, A_BI_OS_POPEN, A_BI_OS_KILL, A_BI_OS_EXIT,
    /* Python-parity builtin (appended so existing ids stay stable) */
    A_BI_DIVMOD,
    /* bulk little-endian f32 -> [f64] decode (appended; ids stay stable) */
    A_BI_F32S,
    /* auto-async fibers: spawn(fn,*args)->handle, join(handle)->result,
       done(handle)->bool, cancel(handle)->handle (appended) */
    A_BI_FIB_SPAWN, A_BI_FIB_JOIN, A_BI_FIB_DONE, A_BI_FIB_CANCEL,
    /* std.math elementwise ufunc + flat-reduction kernels over [f64]
       lists (appended so existing builtin ids stay stable) */
    A_BI_MATH_EW_UN, A_BI_MATH_EW_BIN, A_BI_MATH_EW_BIN_SCALAR,
    A_BI_MATH_EW_REDUCE,
    /* batched matmul + batched vec-mat einsum kernels (appended so
       existing builtin ids stay stable) */
    A_BI_LINALG_BMM, A_BI_LINALG_EINSUM2,
    /* kernel_ops dense-array kernels (appended so existing builtin ids
       stay stable) */
    A_BI_KERNELS_FUSED_ADD, A_BI_KERNELS_FUSED_SUB, A_BI_KERNELS_FUSED_MUL, A_BI_KERNELS_FUSED_DIV,
    A_BI_KERNELS_FUSED_MUL_ADD, A_BI_KERNELS_FUSED_SCALE, A_BI_KERNELS_FUSED_CLAMP, A_BI_KERNELS_DOT,
    A_BI_KERNELS_REDUCE_SUM, A_BI_KERNELS_REDUCE_MAX, A_BI_KERNELS_REDUCE_MIN, A_BI_KERNELS_REDUCE_MEAN,
    A_BI_KERNELS_REDUCE_ARGMAX, A_BI_KERNELS_REDUCE_ARGMIN, A_BI_KERNELS_MATVEC, A_BI_KERNELS_MATMUL,
    A_BI_KERNELS_TRANSPOSE, A_BI_KERNELS_RELU, A_BI_KERNELS_SIGMOID, A_BI_KERNELS_TANH,
    A_BI_KERNELS_NORMALIZE, A_BI_KERNELS_BIAS_RELU, A_BI_KERNELS_SOFTMAX, A_BI_KERNELS_SOFTMAX_ROWS,
    A_BI_KERNELS_FUSED_POW, A_BI_KERNELS_FUSED_MIN, A_BI_KERNELS_FUSED_MAX, A_BI_KERNELS_FUSED_SQRT,
    A_BI_KERNELS_FUSED_EXP, A_BI_KERNELS_FUSED_LOG, A_BI_KERNELS_FUSED_RECIPROCAL, A_BI_KERNELS_REDUCE_PROD,
    A_BI_KERNELS_REDUCE_VAR, A_BI_KERNELS_REDUCE_STD, A_BI_KERNELS_REDUCE_NORM, A_BI_KERNELS_OUTER,
    A_BI_KERNELS_EYE, A_BI_KERNELS_ZEROS, A_BI_KERNELS_ONES, A_BI_KERNELS_FULL,
    A_BI_KERNELS_TRACE, A_BI_KERNELS_DIAG, A_BI_KERNELS_RESHAPE, A_BI_KERNELS_GELU,
    A_BI_KERNELS_SILU, A_BI_KERNELS_ELU, A_BI_KERNELS_LEAKY_RELU, A_BI_KERNELS_SOFTPLUS,
    A_BI_KERNELS_MISH, A_BI_KERNELS_RMS_NORM, A_BI_KERNELS_LAYER_NORM, A_BI_KERNELS_LAYER_NORM_ROWS,
    A_BI_KERNELS_ATTENTION_SCORES, A_BI_KERNELS_ATTENTION, A_BI_KERNELS_CONV1D, A_BI_KERNELS_MAX_POOL1D,
    A_BI_KERNELS_AVG_POOL1D, A_BI_KERNELS_QUANTIZE_INT8, A_BI_KERNELS_DEQUANTIZE_INT8,
    A_BI_KERNELS_LOG_SOFTMAX,
    /* low-precision dtype codecs, fused training kernels, and transposed
       products used by the std:ml autograd layer */
    A_BI_KERNELS_DT_ROUND, A_BI_KERNELS_DT_ROUND_ARR, A_BI_KERNELS_DT_BITS,
    A_BI_KERNELS_DT_BITS_ARR, A_BI_KERNELS_DT_FROM_BITS, A_BI_KERNELS_DT_FROM_BITS_ARR,
    A_BI_KERNELS_DT_NAME, A_BI_KERNELS_DT_ITEMSIZE,
    A_BI_KERNELS_LINEAR, A_BI_KERNELS_MATMUL_NT, A_BI_KERNELS_MATMUL_TN,
    A_BI_KERNELS_COLSUM,
    /* float32 element storage constructor: f32list(seq) -> [f32] */
    A_BI_F32LIST,
    /* element-storage descriptor: array_dtype(xs) -> "f32" | "f64" | ... */
    A_BI_ARRAY_DTYPE,
    /* dtype-tagged bulk little-endian array decode into [f64] (appended) */
    A_BI_BULK_DECODE,
    A_BI_ARR_SHARES_MEMORY,
    /* process argument list (appended so existing builtin ids stay stable) */
    A_BI_OS_ARGV,
    /* half-precision element storage constructors (appended; ids stay
       stable): f16s(src, off, count) -> [f16], bf16s(...) -> [bf16] */
    A_BI_F16S, A_BI_BF16S,
    /* std:nn row kernels (appended so existing builtin ids stay stable):
       math_ew_norm(xs, eps, gamma, beta), math_ew_softmax(xs, temperature) */
    A_BI_MATH_EW_NORM, A_BI_MATH_EW_SOFTMAX,
    /* matvec with the residual added in the row write (appended): */
    A_BI_LINALG_MATVEC_ADD_T,
    A_BI_COUNT
};

/* ---- runtime entry points (implemented in a_runtime.c) ----
 * All return aval unless noted. n/argv-style helpers take (uint64_t, aval*). */

/* value predicates / conversion */
aval a_truthy_raw_slow(aval v);     /* returns 0 or 1 (plain u64) */
aval a_not(aval v);                 /* logical not -> A_TRUE/A_FALSE */
aval a_neg_slow(aval v);            /* unary - */
aval a_bnot_slow(aval v);           /* ~ */

/* inline int limit: inline ints cover [-2^46, 2^46). */
#define A_INT_LIM ((int64_t)(INT64_C(1) << 46))
static inline int a_in_inline_range(int64_t v) { return v >= -A_INT_LIM && v < A_INT_LIM; }
static inline aval a_bool_inline(int b) { return b ? A_TRUE : A_FALSE; }
static inline aval a_double_canon(double d) {
    /* Mirror mkdouble() in the .c: canonicalize NaN so its bit pattern
       never collides with the tagged space. */
    if (d != d) return (aval)0x7FF8000000000000ULL;
    return a_mkdouble(d);
}
static inline aval a_truthy_raw(aval v) {
    if (a_is_int(v)) return (aval)(a_int_val(v) != 0);
    if (a_is_double(v)) return (aval)(a_double_val(v) != 0.0);
    if (v == A_NONE) return (aval)0;
    if (v == A_TRUE) return (aval)1;
    if (v == A_FALSE) return (aval)0;
    return a_truthy_raw_slow(v);
}
static inline aval a_neg(aval v) {
    if (a_is_int(v)) {
        int64_t i = a_int_val(v);
        if (i != -A_INT_LIM) return a_mkint(-i);
    }
    return a_neg_slow(v);
}
static inline aval a_bnot(aval v) {
    if (a_is_int(v)) {
        int64_t r = ~a_int_val(v);
        if (a_in_inline_range(r)) return a_mkint(r);
    }
    return a_bnot_slow(v);
}
aval a_str(aval v);                 /* str(v): display format */
aval a_repr(aval v);                /* repr(v): quoted strings */
aval a_len(aval v);                 /* len(v) */
aval a_int(aval v);                 /* int(v) */
aval a_float(aval v);               /* float(v) */
aval a_bool(aval v);                /* bool(v) */
aval a_type_name(aval v);           /* type name string */

/* arithmetic / comparison (richly typed, with header fast paths) */
aval a_add_slow(aval l, aval r);
aval a_sub_slow(aval l, aval r);
aval a_mul_slow(aval l, aval r);
aval a_div_slow(aval l, aval r);
aval a_floordiv_slow(aval l, aval r);
aval a_mod_slow(aval l, aval r);
aval a_pow(aval l, aval r);
aval a_eq_slow(aval l, aval r);
aval a_ne_slow(aval l, aval r);
aval a_lt_slow(aval l, aval r);
aval a_le_slow(aval l, aval r);
aval a_gt_slow(aval l, aval r);
aval a_ge_slow(aval l, aval r);

static inline aval a_add(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t a = a_int_val(l), b = a_int_val(r), res;
        if (!((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))) {
            res = a + b;
            if (a_in_inline_range(res)) return a_mkint(res);
        }
        return a_add_slow(l, r);
    }
    if (a_is_double(l) && a_is_double(r))
        return a_double_canon(a_double_val(l) + a_double_val(r));
    return a_add_slow(l, r);
}
static inline aval a_sub(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t a = a_int_val(l), b = a_int_val(r), res;
        if (!((b > 0 && a < INT64_MIN + b) || (b < 0 && a > INT64_MAX + b))) {
            res = a - b;
            if (a_in_inline_range(res)) return a_mkint(res);
        }
        return a_sub_slow(l, r);
    }
    if (a_is_double(l) && a_is_double(r))
        return a_double_canon(a_double_val(l) - a_double_val(r));
    return a_sub_slow(l, r);
}
static inline aval a_mul(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t a = a_int_val(l), b = a_int_val(r);
        /* Tier 1: |a|,|b| < 2^31 -> product < 2^62 fits i64; only the
           inline-range check remains (no idiv on the hot path). */
        if (a > -2147483648LL && a < 2147483648LL &&
            b > -2147483648LL && b < 2147483648LL) {
            int64_t res = a * b;
            if (a_in_inline_range(res)) return a_mkint(res);
            return a_mul_slow(l, r);
        }
        /* Tier 2: large operand — rare; keep the division guard. */
        int64_t ub = b < 0 ? -b : b;
        int64_t ua = a < 0 ? -a : a;
        if (ua <= A_INT_LIM / ub) {
            int64_t res = a * b;
            if (a_in_inline_range(res)) return a_mkint(res);
        }
        return a_mul_slow(l, r);
    }
    if (a_is_double(l) && a_is_double(r))
        return a_double_canon(a_double_val(l) * a_double_val(r));
    return a_mul_slow(l, r);
}
static inline aval a_div(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t a = a_int_val(l), b = a_int_val(r);
        if (b != 0 && !(a == INT64_MIN && b == -1)) {
            int64_t res = a / b;
            if (a_in_inline_range(res)) return a_mkint(res);
        }
        return a_div_slow(l, r);
    }
    if (a_is_double(l) && a_is_double(r)) {
        double b = a_double_val(r);
        if (b == 0.0) return a_div_slow(l, r);
        return a_double_canon(a_double_val(l) / b);
    }
    return a_div_slow(l, r);
}
static inline aval a_mod(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t a = a_int_val(l), b = a_int_val(r);
        if (b != 0 && b != -1) {
            int64_t res = a % b;
            if (a_in_inline_range(res)) return a_mkint(res);
        } else if (b == -1) {
            return a_mkint(0);
        }
        return a_mod_slow(l, r);
    }
    return a_mod_slow(l, r);
}
static inline aval a_eq(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r))
        return a_bool_inline(a_int_val(l) == a_int_val(r));
    if (a_is_double(l) && a_is_double(r))
        return a_bool_inline(a_double_val(l) == a_double_val(r));
    if (l == r && (l == A_TRUE || l == A_FALSE || l == A_NONE))
        return A_TRUE;
    return a_eq_slow(l, r);
}
static inline aval a_ne(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r))
        return a_bool_inline(a_int_val(l) != a_int_val(r));
    if (a_is_double(l) && a_is_double(r))
        return a_bool_inline(a_double_val(l) != a_double_val(r));
    if (l == r && (l == A_TRUE || l == A_FALSE || l == A_NONE))
        return A_FALSE;
    return a_ne_slow(l, r);
}
static inline aval a_lt(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r))
        return a_bool_inline(a_int_val(l) < a_int_val(r));
    if ((a_is_int(l) || a_is_double(l)) && (a_is_int(r) || a_is_double(r))) {
        double a = a_is_int(l) ? (double)a_int_val(l) : a_double_val(l);
        double b = a_is_int(r) ? (double)a_int_val(r) : a_double_val(r);
        return a_bool_inline(a < b);
    }
    return a_lt_slow(l, r);
}
static inline aval a_le(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r))
        return a_bool_inline(a_int_val(l) <= a_int_val(r));
    if ((a_is_int(l) || a_is_double(l)) && (a_is_int(r) || a_is_double(r))) {
        double a = a_is_int(l) ? (double)a_int_val(l) : a_double_val(l);
        double b = a_is_int(r) ? (double)a_int_val(r) : a_double_val(r);
        return a_bool_inline(a <= b);
    }
    return a_le_slow(l, r);
}
static inline aval a_gt(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r))
        return a_bool_inline(a_int_val(l) > a_int_val(r));
    if ((a_is_int(l) || a_is_double(l)) && (a_is_int(r) || a_is_double(r))) {
        double a = a_is_int(l) ? (double)a_int_val(l) : a_double_val(l);
        double b = a_is_int(r) ? (double)a_int_val(r) : a_double_val(r);
        return a_bool_inline(a > b);
    }
    return a_gt_slow(l, r);
}
static inline aval a_ge(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r))
        return a_bool_inline(a_int_val(l) >= a_int_val(r));
    if ((a_is_int(l) || a_is_double(l)) && (a_is_int(r) || a_is_double(r))) {
        double a = a_is_int(l) ? (double)a_int_val(l) : a_double_val(l);
        double b = a_is_int(r) ? (double)a_int_val(r) : a_double_val(r);
        return a_bool_inline(a >= b);
    }
    return a_ge_slow(l, r);
}
aval a_contains(aval cont, aval item);
aval a_in_range_inclusive(aval v, aval lo, aval hi); /* lo <= v <= hi */

/* bitwise / shifts (with header fast paths) */
aval a_band_slow(aval l, aval r);
aval a_bor_slow(aval l, aval r);
aval a_bxor_slow(aval l, aval r);
aval a_shl_slow(aval l, aval r);
aval a_shr_slow(aval l, aval r);

static inline aval a_band(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t v = a_int_val(l) & a_int_val(r);
        if (a_in_inline_range(v)) return a_mkint(v);
    }
    return a_band_slow(l, r);
}
static inline aval a_bor(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t v = a_int_val(l) | a_int_val(r);
        if (a_in_inline_range(v)) return a_mkint(v);
    }
    return a_bor_slow(l, r);
}
static inline aval a_bxor(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t v = a_int_val(l) ^ a_int_val(r);
        if (a_in_inline_range(v)) return a_mkint(v);
    }
    return a_bxor_slow(l, r);
}
static inline aval a_shl(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t s = a_int_val(r);
        if (s >= 0 && s <= 63) {
            int64_t v = (int64_t)((uint64_t)a_int_val(l) << s);
            if (a_in_inline_range(v)) return a_mkint(v);
        }
    }
    return a_shl_slow(l, r);
}
static inline aval a_shr(aval l, aval r) {
    if (a_is_int(l) && a_is_int(r)) {
        int64_t s = a_int_val(r);
        if (s >= 0 && s <= 63) {
            int64_t v = a_int_val(l) >> s;
            if (a_in_inline_range(v)) return a_mkint(v);
        }
    }
    return a_shr_slow(l, r);
}

/* objects */
aval a_str_new(const char *p, uint64_t len);
aval a_char_new(const char *p, uint64_t len);
aval a_str_concat(aval l, aval r);
aval a_str_join(uint64_t n, aval *items);       /* join with "" */
aval a_str_joinsep(aval sep, uint64_t n, aval *items);
aval a_list_new(uint64_t n, aval *items);       /* list literal */
aval a_list_from_iter(aval it);                 /* collect iterable -> list */
aval a_tuple_new(uint64_t n, aval *items);
aval a_dict_new(void);
aval a_dict_set(aval d, aval k, aval v);
aval a_dict_get(aval d, aval k, aval dflt);     /* dflt may be A_NONE */
aval a_dict_has(aval d, aval k);                /* a_bool(key in d) */
aval a_set_new(void);
aval a_set_add(aval s, aval v);
aval a_range_new(aval lo, aval hi, aval step);
int64_t a_range_bound(aval v, int64_t is_step);  /* expect_int64, range() wording */
int64_t a_range_len(aval v);                     /* T_RANGE trip count, -1 otherwise */

/* indexing / slicing */
aval a_getitem(aval obj, aval idx);             /* str/list/tuple/dict */
aval a_setitem(aval obj, aval idx, aval val);   /* list/dict */
aval a_slice(aval obj, aval lo, aval hi, aval step); /* lo/hi/step may be A_NONE */

/* iteration protocol: iter = a_iter_new(v); loop a_iter_next(it,&out) */
aval a_iter_new(aval v);
aval a_iter_next(aval it, aval *out);           /* returns 1/0 */

/* functions / calls */
aval a_fnon_new(uint64_t entry, aval env, const char *name);
aval a_fnon_new_ex(uint64_t entry, aval env, const char *name,
                   const char *sig, const char *doc);
aval a_closure_env_new(uint64_t n);
aval a_env_set(aval env, uint64_t i, aval v);
aval a_env_get(aval env, uint64_t i);
aval a_call(aval fn, uint64_t n, aval *argv);   /* dispatch A-fn or builtin */
/* Call-frame tracking for panic tracebacks: codegen emits a_frame_push()
   in each function prologue and a_frame_pop() before every return. */
void a_frame_push(const char *name, const char *file, int line);
void a_pin_slot(void *p);
void a_frame_pop(void);
/* Deterministic-region escape hatch: codegen emits a_promote(retval)
   before frame pop on value-returning paths so the returned object (and
   everything it transitively references) survives the region sweep.
   No-op when regions are disabled (A_REGIONS=0) or GC is off. */
void a_promote(aval v);
/* Raw-store region barrier for codegen that emits direct stores into
   heap-object aval fields (typed ABI): call AFTER the store with the
   slot address (or use a_region_barrier_range for n consecutive aval
   slots). Unboxed scalar fields (i64/f64/bool/char) never hold A object
   pointers — emit no barrier for them. No-op when regions are disabled
   (A_REGIONS=0) or GC is off. */
void a_region_barrier(aval container, aval *slot);
void a_region_barrier_range(aval container, aval *slots, uint64_t n);

/* Source line of the statement currently executing; the x86-64 asm emitter
   stores it before each statement so `<module>` frames (which push line 0)
   still report a usable location in panics and tracebacks. */
extern int a_stmt_line;
/* argv holds n positional args followed by nkw (name, value) pairs.
   Named args are only meaningful for T_PYOBJ receivers (Python kwargs);
   other receiver kinds panic when nkw > 0. */
aval a_method(aval obj, const char *name, uint64_t n, uint64_t nkw, aval *argv);
aval a_getattr(aval obj, const char *name);     /* field access */
aval a_unwrap(aval v);                          /* postfix ! */
aval a_some_new(aval v);                        /* Some(v) option value */
int a_is_option(aval v);                        /* 1 when v is Some(...)/None */
aval a_try_result(aval v);                      /* helper for err propagation */

/* builtins */
aval a_builtin(uint64_t id);                    /* materialize builtin FNON */
aval a_bi_call(uint64_t id, uint64_t n, aval *argv); /* direct builtin dispatch */

/* `a test` harness: runs each (name, fn) pair in a forked child so a panic
   in one test does not stop the suite. Returns 0 when all pass. */
typedef aval (*a_test_fn)(aval *argv);
int a_test_main(uint64_t n, const char * const *names, a_test_fn const *fns);
int64_t a_int_full(aval v);                     /* unbox any int aval */
uint64_t a_builtin_count(void);
const char *a_builtin_name(uint64_t id);

/* misc runtime */
aval a_panic_msg(const char *msg);              /* prints + exit(1), noreturn-ish */
aval a_printv(uint64_t n, aval *argv);          /* print: space-sep + \n, stdout */
aval a_eprintv(uint64_t n, aval *argv);         /* eprint -> stderr */
/* print/eprint with keyword options: sep/end are string avals or A_NONE
 * (defaults " " / "\n"), file is A_NONE/A_STDOUT/A_STDERR (or a future IO
 * stream aval), is_stderr selects the default stream like eprint. */
aval a_print_opts(uint64_t n, aval *argv, aval sep, aval end, aval file,
                  int is_stderr);
void a_runtime_init(void);                      /* idempotent */
/* Process argument list, stored by the emitted `main` so `os.args()` reports
   the same argv a directly executed binary sees. argv is the CRT's char**;
   the runtime only reads it. */
void a_runtime_set_args(int argc, char **argv);

/* object predicates used by codegen-free helpers */
int a_obj_is_instance(aval v, const char *type_name); /* isinstance-ish */

/* ---- exported fast paths (implemented in fastpath.c) ----
 * Same semantics as the static inline fast paths above, but callable from
 * non-C codegen (the LLVM backend emits calls to these instead of the
 * *_slow entry points). Each handles the inline-int / double cases inline
 * and tail-calls the corresponding *_slow variant otherwise. */
aval a_add_fast(aval l, aval r);
aval a_sub_fast(aval l, aval r);
aval a_mul_fast(aval l, aval r);
aval a_div_fast(aval l, aval r);
aval a_floordiv_fast(aval l, aval r);
aval a_mod_fast(aval l, aval r);
aval a_pow_fast(aval l, aval r);
aval a_eq_fast(aval l, aval r);
aval a_ne_fast(aval l, aval r);
aval a_lt_fast(aval l, aval r);
aval a_le_fast(aval l, aval r);
aval a_gt_fast(aval l, aval r);
aval a_ge_fast(aval l, aval r);
aval a_neg_fast(aval v);
aval a_bnot_fast(aval v);
aval a_not_fast(aval v);
aval a_truthy_raw_fast(aval v);
aval a_band_fast(aval l, aval r);
aval a_bor_fast(aval l, aval r);
aval a_bxor_fast(aval l, aval r);
aval a_shl_fast(aval l, aval r);
aval a_shr_fast(aval l, aval r);

#endif /* ASTRA_A_RUNTIME_H */

/* codegen-support helpers */
aval a_i64n(long long v);
int a_is_propagate(aval v);
aval a_match_fail(aval subj);
aval a_list_push(aval list, aval v);
aval a_list_append_int(aval list, aval v);  /* append preferring packed-int storage */
aval a_list_pack(aval v);                   /* pack all-int list -> int64 storage */
aval a_setattr(aval obj, const char *name, aval v);
