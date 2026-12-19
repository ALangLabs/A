#include "a_runtime_internal.h"

/* ------------------------------------------------------------------ */
/* implicit parallelism helpers                                        */
/* ------------------------------------------------------------------ */

/* Parallel collection paths only fire for large inputs and only when the
   per-element work is provably free of shared mutable state:
   - sum(): packed int64 storage, integer addition is associative, and we
     prove no overflow (which would promote to double and reorder results).
   - map()/filter(): the callable must be a *builtin* fnon from a whitelist
     of pure unary functions (see par_pure_builtin). Arbitrary A closures
     are rejected: generated code mutates frame stacks/closure envs that
     are not thread-safe, so calling them from pool workers would race. */

/* a_i64_abs_u64 lives in a_runtime_internal.h. */

/* chunk partial sums: packed int64 storage */
typedef struct {
    const int64_t *src;
    int64_t *parts;
    int64_t grain;
} ASumParCtx;

static void sum_par_chunk(void *vctx, int64_t lo, int64_t hi) {
    ASumParCtx *c = (ASumParCtx *)vctx;
    int64_t s = 0;
    /* Caller proved the whole-list sum cannot overflow int64, so every
       partial sum is exact and chunk order does not matter. */
    for (int64_t i = lo; i < hi; ++i) s += c->src[i];
    c->parts[lo / c->grain] = s;
}

/* chunk partial sums: aval element storage (all elements verified int) */
typedef struct {
    const aval *src;
    int64_t *parts;
    int64_t grain;
} ASumParAvCtx;

static void sum_par_chunk_av(void *vctx, int64_t lo, int64_t hi) {
    ASumParAvCtx *c = (ASumParAvCtx *)vctx;
    int64_t s = 0;
    for (int64_t i = lo; i < hi; ++i) s += int_val_full(c->src[i]);
    c->parts[lo / c->grain] = s;
}

/* Whitelist: pure unary builtins that (a) accept exactly one argument,
   (b) never consume or mutate their argument or any shared runtime/user
   state, and (c) only touch thread-safe runtime paths (xmalloc, the
   mutex-guarded int box, per-thread string arenas — see A_RT_TLS).

   Deliberately EXCLUDED:
   - Iterable consumers (min, max, sum, list, tuple, set, dict, sorted,
     reversed, enumerate, zip, join): they drain iterator state or sort
     in place, so the same object appearing twice in the input (or an
     iterator element) would race / change observable behavior.
   - Stateful/IO builtins (print, input, random*, net_*, write_*,
     remove_*, log_*, metrics_*, trace_*, terminal_*, unsafe_*, arena_*,
     py_*, repl_*, env_get, time_*): shared globals, PRNG state, or side
     effects that make parallel evaluation observably different.
   - Multi-argument builtins: they would panic on the single map argument
     anyway, so whitelisting them buys nothing. */
static int par_pure_builtin(aval fn, a_builtin_fn *out) {
    AObj *o = obj_of(fn);
    if (!o || o->type != T_FNON) return 0;
    AFnon *f = (AFnon *)o;
    if (!(f->flags & FNON_BUILTIN)) return 0;
    a_builtin_fn bf = (a_builtin_fn)(uintptr_t)f->entry;
    static const a_builtin_fn ok[] = {
        /* math kernels */
        bi_abs, bi_sqrt, bi_sin, bi_cos, bi_tan, bi_asin, bi_acos, bi_atan,
        bi_exp, bi_log, bi_log2, bi_log10, bi_floor, bi_ceil, bi_trunc,
        bi_round, bi_fabs,
        /* integer / bit kernels */
        bi_i8, bi_i16, bi_i32, bi_u8, bi_u16, bi_u32, bi_f32,
        bi_ctz, bi_clz, bi_popcount, bi_bswap,
        /* conversions and predicates (read-only on their argument;
           str/repr format containers via arr_elem, never mutate) */
        bi_len, bi_str, bi_int, bi_float, bi_bool, bi_repr, bi_type,
        bi_expect, bi_likely, bi_unlikely,
        /* non-consuming value constructors / wrappers */
        bi_range, bi_some, bi_ok, bi_err,
        /* function/struct introspection */
        bi_struct_name, bi_struct_methods, bi_fn_signature, bi_fn_doc,
        /* json.* one-argument helpers (stateless parser/formatter) */
        bi_json_parse, bi_json_stringify, bi_json_pretty,
        bi_json_is_valid, bi_json_kind, bi_json_len, bi_json_keys,
        bi_json_as_str, bi_json_as_int, bi_json_as_float, bi_json_as_bool,
        bi_json_as_array, bi_json_as_map,
        /* bytes / binary codecs (allocate fresh results) */
        bi_bytes_new, bi_bytes_to_str, bi_bytes_decode_utf8,
        bi_str_encode_utf8, bi_binary_decode,
        /* read-only filesystem probes (thread-safe syscalls) */
        bi_read_file, bi_read_bytes, bi_file_exists, bi_file_size,
        bi_list_dir
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); ++i)
        if (bf == ok[i]) { *out = bf; return 1; }
    return 0;
}

typedef struct {
    const AArr *a;
    a_builtin_fn bf;
    aval *res;      /* map: per-index results */
    unsigned char *keep; /* filter: per-index truthiness */
} AMapParCtx;

static void map_par_chunk(void *vctx, int64_t lo, int64_t hi) {
    AMapParCtx *c = (AMapParCtx *)vctx;
    for (int64_t i = lo; i < hi; ++i) {
        aval one[1] = { arr_elem(c->a, (uint64_t)i) };
        aval r = c->bf(1, one);
        if (c->res) c->res[i] = r;
        else c->keep[i] = truthy(r) ? 1 : 0;
    }
}

static AArr *iterable_arr(aval v, aval *tmp) {
    AObj *o = obj_of(v);
    if (o && (o->type == T_LIST || o->type == T_TUPLE || o->type == T_SET))
        return (AArr *)o;
    *tmp = collect_iterable(v);
    return (AArr *)obj_of(*tmp);
}

aval bi_sum(uint64_t n, aval *argv) {
    want_args("sum", n, 1, 2);
    aval acc = n == 2 ? argv[1] : mkint_full(0);
    if (!is_num(acc)) panicf("sum() start must be a number");
    aval tmp;
    AArr *a = iterable_arr(argv[0], &tmp);
    /* Parallel fast path: integer lists (packed int64 or aval storage with
       every element an int) with an integer start, large enough to
       amortize dispatch, and provably no int64 overflow (serial semantics
       promote to double on overflow, which would make chunked partial
       sums observably different). The validation scan is a single cheap
       pass — far cheaper than the serial per-element binary_arith. */
    if (is_int_val(acc) && a->h.len >= A_PAR_MIN_ELEMS &&
        a_par_workers() > 1) {
        int64_t len = (int64_t)a->h.len;
        uint64_t mx = 0;
        int allint = 1;
        if (arr_packed(a)) {
            for (int64_t i = 0; i < len; ++i) {
                uint64_t m = a_i64_abs_u64(a->iitems[i]);
                if (m > mx) mx = m;
            }
        } else if (a->items) {
            for (int64_t i = 0; i < len; ++i) {
                aval v = a->items[i];
                if (!is_int_val(v)) { allint = 0; break; }
                uint64_t m = a_i64_abs_u64(int_val_full(v));
                if (m > mx) mx = m;
            }
        } else allint = 0;
        int64_t start = int_val_full(acc);
        uint64_t smag = a_i64_abs_u64(start);
        /* |total| <= mx*len + smag must stay <= INT64_MAX so no partial or
           running sum can overflow (and thus promote to double). */
        if (allint && (mx == 0 || (mx <= (uint64_t)INT64_MAX / (uint64_t)len &&
                        smag <= (uint64_t)INT64_MAX - mx * (uint64_t)len))) {
            int w = a_par_workers();
            int64_t target = (int64_t)w * 8;
            if (target < 1) target = 1;
            int64_t grain = (len + target - 1) / target;
            if (grain < 1) grain = 1;
            int64_t nchunks = (len + grain - 1) / grain;
            /* nchunks <= workers*8 < the pool's chunk cap, so a_par_for
               keeps this exact grain and lo/grain is a stable index. */
            int64_t *parts = (int64_t *)xmalloc((size_t)nchunks * sizeof(int64_t));
            if (arr_packed(a)) {
                ASumParCtx c = { a->iitems, parts, grain };
                a_par_for(len, grain, sum_par_chunk, &c);
            } else {
                ASumParAvCtx c = { a->items, parts, grain };
                a_par_for(len, grain, sum_par_chunk_av, &c);
            }
            int64_t total = start;
            for (int64_t i = 0; i < nchunks; ++i) total += parts[i];
            free(parts);
            return mkint_full(total);
        }
    }
    /* Serial packed-int fast path: binary_arith per element costs a call
       plus kind dispatch for what is a bare int64 add. Run the adds
       directly and switch to the generic double-promoting path at the
       first overflow — bit-identical to binary_arith's int+int ->
       mkdouble((double)a + (double)b) promotion. */
    if (arr_packed(a) && is_int_val(acc)) {
        int64_t s = int_val_full(acc);
        uint64_t len = a->h.len;
        uint64_t i = 0;
        for (; i < len; ++i) {
            int64_t v = a->iitems[i];
            int64_t r = s + v;
            /* signed overflow iff operands share a sign and the result
               differs (two's-complement trick, no builtin needed) */
            if (((s ^ r) & (v ^ r)) < 0) {
                double ds = (double)s + (double)v;
                for (++i; i < len; ++i) ds += (double)a->iitems[i];
                return mkdouble(ds);
            }
            s = r;
        }
        return mkint_full(s);
    }
    for (uint64_t i = 0; i < a->h.len; ++i) {
        aval item = arr_elem(a, i);
        if (!is_num(item))
            panicf("unsupported operand type(s) for +: '%s' and '%s'",
                   type_name_cstr(acc), type_name_cstr(item));
        acc = binary_arith(acc, item, '+', "+");
    }
    return acc;
}

aval bi_range(uint64_t n, aval *argv) {
    want_args("range", n, 1, 3);
    int64_t lo = 0, hi, step = 1;
    if (n == 1) hi = expect_int64(argv[0], "range() argument");
    else {
        lo = expect_int64(argv[0], "range() argument");
        hi = expect_int64(argv[1], "range() argument");
        if (n == 3) step = expect_int64(argv[2], "range() step");
    }
    return a_range_new(mkint_full(lo), mkint_full(hi), mkint_full(step));
}

aval bi_set(uint64_t n, aval *argv) {
    want_args("set", n, 0, 1);
    aval s = a_set_new();
    if (n == 1) {
        aval tmp = collect_iterable(argv[0]);
        AArr *a = (AArr *)obj_of(tmp);
        if (arr_packed(a) || arr_f32(a)) {
            /* Packed int / f32 storage has no aval items array; box once
               into a buffer, then bulk-add with a single membership
               structure (was a linear values_equal scan per element:
               O(n^2)). */
            AVec v = { NULL, 0, 0 };
            for (uint64_t i = 0; i < a->h.len; ++i)
                avec_push(&v, arr_elem(a, i));
            set_add_bulk((AArr *)obj_of(s), v.p, v.len);
            free(v.p);
        } else {
            set_add_bulk((AArr *)obj_of(s), a->items, a->h.len);
        }
    }
    return s;
}

aval bi_tuple(uint64_t n, aval *argv) {
    want_args("tuple", n, 0, 1);
    if (n == 0) return a_tuple_new(0, NULL);
    aval tmp;
    AArr *a = iterable_arr(argv[0], &tmp);
    if (arr_packed(a)) {
        /* packed int storage has no aval items array; copy elementwise
           into an exact-size buffer (no AVec regrowth) */
        uint64_t len = a->h.len;
        aval *v = (aval *)xmalloc((size_t)(len ? len : 1) * sizeof(aval));
        for (uint64_t i = 0; i < len; ++i)
            v[i] = mkint_full(a->iitems[i]);
        return a_list_take_vec(v, len, 1);
    }
    if (arr_boolb(a) || arr_f32(a)) {
        uint64_t len = a->h.len;
        aval *v = (aval *)xmalloc((size_t)(len ? len : 1) * sizeof(aval));
        for (uint64_t i = 0; i < len; ++i) v[i] = arr_elem(a, i);
        aval r = a_tuple_new(len, v);
        free(v);
        return r;
    }
    return a_tuple_new(a->h.len, a->items);
}

aval bi_list(uint64_t n, aval *argv) {
    want_args("list", n, 0, 1);
    if (n == 0) return a_list_new(0, NULL);
    /* Already-materialized containers: copy the element storage directly
       instead of round-tripping every element through the iterator
       protocol (which also forced packed int lists back to aval). */
    AObj *o = obj_of(argv[0]);
    if (o && (o->type == T_LIST || o->type == T_TUPLE || o->type == T_SET)) {
        AArr *a = (AArr *)o;
        /* Densify an all-integer list first so the copy below keeps packed
           i64 storage and sorts with sort_ints (radix/insertion hybrid)
           instead of the generic aval comparator: s.append loop builds are
           the common way lists of numbers reach sorted(). */
        if (o->type == T_LIST) arr_try_pack(a);
        AArr *out = (AArr *)xmalloc(sizeof(AArr));
        out->store = NULL;   /* not sharing a CoW store */
        out->stride = 1;
        out->h.type = T_LIST;
        out->h.len = a->h.len;
        out->h.cap = a->h.len;
        out->items = NULL;
        out->iitems = NULL;
        out->flags = 0;
        if (arr_packed(a)) {
            out->iitems = (int64_t *)xmalloc((size_t)(a->h.len ? a->h.len : 1) * sizeof(int64_t));
            if (a->h.len) memcpy(out->iitems, a->iitems, (size_t)a->h.len * sizeof(int64_t));
            arr_iitems_raw(out);
            out->flags = ARR_F_PACKED;
        } else if (arr_f32(a)) {
            out->iitems = (int64_t *)xmalloc((size_t)(a->h.len ? a->h.len : 1) * sizeof(float));
            if (a->h.len) memcpy(out->iitems, a->iitems, (size_t)a->h.len * sizeof(float));
            arr_iitems_raw(out);
            out->flags = ARR_F_F32;
        } else {
            out->items = (aval *)xmalloc((size_t)(a->h.len ? a->h.len : 1) * sizeof(aval));
            if (a->h.len) {
                if (a->items) memcpy(out->items, a->items, (size_t)a->h.len * sizeof(aval));
                else for (uint64_t i = 0; i < a->h.len; ++i) out->items[i] = arr_elem(a, i);
            }
        }
        return mkobj(&out->h);
    }
    return collect_iterable(argv[0]);
}

aval bi_dict(uint64_t n, aval *argv) {
    want_args("dict", n, 0, 1);
    aval d = a_dict_new();
    if (n == 1) {
        if (kind_of(argv[0]) == K_DICT) {
            ADict *o = (ADict *)obj_of(argv[0]);
            for (uint64_t i = 0; i < o->h.len; ++i) dict_put((ADict *)obj_of(d), o->pairs[i].k, o->pairs[i].v);
        } else {
            aval tmp = collect_iterable(argv[0]);
            AArr *a = (AArr *)obj_of(tmp);
            for (uint64_t i = 0; i < a->h.len; ++i) {
                aval p = arr_elem(a, i);
                if (kind_of(p) != K_LIST && kind_of(p) != K_TUPLE)
                    panicf("cannot convert dictionary update sequence element #%llu", (unsigned long long)i);
                AArr *pa = (AArr *)obj_of(p);
                if (pa->h.len != 2) panicf("dictionary update sequence element has length %u; 2 is required", pa->h.len);
                dict_put((ADict *)obj_of(d), arr_elem(pa, 0), arr_elem(pa, 1));
            }
        }
    }
    return d;
}

aval bi_map(uint64_t n, aval *argv) {
    want_args("map", n, 2, 2);
    /* A calls map(xs, f); accept either order. */
    if (kind_of(argv[1]) == K_FNON) { aval tmp2 = argv[0]; argv[0] = argv[1]; argv[1] = tmp2; }
    aval tmp;
    AArr *a = iterable_arr(argv[1], &tmp);
    a_builtin_fn bf;
    if (a->h.len >= A_PAR_MIN_ELEMS && par_pure_builtin(argv[0], &bf) &&
        a_par_workers() > 1) {
        /* Parallel map over a whitelisted pure builtin: each worker writes
           disjoint result slots, so output order is identical to serial. */
        aval *res = (aval *)xmalloc((size_t)a->h.len * sizeof(aval));
        AMapParCtx c = { a, bf, res, NULL };
        int64_t len = (int64_t)a->h.len;
        int64_t grain = (len + 4095) / 4096; /* ~4096 elems/chunk */
        a_par_for(len, grain, map_par_chunk, &c);
        aval r = list_from_vec(res, a->h.len, 0);
        free(res);
        return r;
    }
    AVec out = { NULL, 0, 0 };
    for (uint64_t i = 0; i < a->h.len; ++i) {
        aval one[1] = { arr_elem(a, i) };
        avec_push(&out, a_call(argv[0], 1, one));
    }
    aval r = list_from_vec(out.p, out.len, 0);
    free(out.p);
    return r;
}

aval bi_filter(uint64_t n, aval *argv) {
    want_args("filter", n, 2, 2);
    if (kind_of(argv[1]) == K_FNON) { aval tmp2 = argv[0]; argv[0] = argv[1]; argv[1] = tmp2; }
    aval tmp;
    AArr *a = iterable_arr(argv[1], &tmp);
    a_builtin_fn bf;
    if (a->h.len >= A_PAR_MIN_ELEMS && par_pure_builtin(argv[0], &bf) &&
        a_par_workers() > 1) {
        /* Parallel predicate evaluation into a bitmap, then a serial
           order-preserving compaction — identical output to serial. */
        unsigned char *keep = (unsigned char *)xmalloc((size_t)a->h.len);
        memset(keep, 0, (size_t)a->h.len);
        AMapParCtx c = { a, bf, NULL, keep };
        int64_t len = (int64_t)a->h.len;
        int64_t grain = (len + 4095) / 4096;
        a_par_for(len, grain, map_par_chunk, &c);
        AVec out = { NULL, 0, 0 };
        for (uint64_t i = 0; i < a->h.len; ++i)
            if (keep[i]) avec_push(&out, arr_elem(a, i));
        free(keep);
        aval r = list_from_vec(out.p, out.len, 0);
        free(out.p);
        return r;
    }
    AVec out = { NULL, 0, 0 };
    for (uint64_t i = 0; i < a->h.len; ++i) {
        aval item = arr_elem(a, i);
        aval one[1] = { item };
        if (truthy(a_call(argv[0], 1, one))) avec_push(&out, item);
    }
    aval r = list_from_vec(out.p, out.len, 0);
    free(out.p);
    return r;
}

aval bi_any(uint64_t n, aval *argv) { want_args("any", n, 1, 2); if(n==2 && kind_of(argv[0])==K_FNON){ aval t=argv[0]; argv[0]=argv[1]; argv[1]=t; } aval tmp; AArr *a=iterable_arr(argv[0],&tmp); for(uint64_t i=0;i<a->h.len;++i){ aval v=arr_elem(a,i); if(n==2){ aval one[1]={v}; v=a_call(argv[1],1,one); } if(truthy(v)) return A_TRUE; } return A_FALSE; }
aval bi_all(uint64_t n, aval *argv) { want_args("all", n, 1, 2); if(n==2 && kind_of(argv[0])==K_FNON){ aval t=argv[0]; argv[0]=argv[1]; argv[1]=t; } aval tmp; AArr *a=iterable_arr(argv[0],&tmp); for(uint64_t i=0;i<a->h.len;++i){ aval v=arr_elem(a,i); if(n==2){ aval one[1]={v}; v=a_call(argv[1],1,one); } if(!truthy(v)) return A_FALSE; } return A_TRUE; }
aval bi_some(uint64_t n, aval *argv) { want_args("Some", n, 1, 1); return a_some_new(argv[0]); }

aval bi_reduce(uint64_t n, aval *argv) {
    want_args("reduce", n, 3, 3);
    aval tmp;
    AArr *a = iterable_arr(argv[0], &tmp);
    aval acc = argv[1];
    for (uint64_t i = 0; i < a->h.len; ++i) {
        aval two[2] = { acc, arr_elem(a, i) };
        acc = a_call(argv[2], 2, two);
    }
    return acc;
}

aval bi_ok(uint64_t n, aval *argv) { want_args("ok", n, 1, 1); return mkobj(result_new(1, 0, argv[0])); }
aval bi_err(uint64_t n, aval *argv) { want_args("err", n, 1, 1); return mkobj(result_new(0, 0, argv[0])); }
aval bi_sorted(uint64_t n, aval *argv) {
    want_args("sorted", n, 1, 1);
    /* Fast path for already-materialized containers: copy the element
       storage directly (identical order to what collect_iterable's
       iterator yields) and keep packed int storage, so the sort runs on
       int64s via sort_ints instead of avals via sort_arr — and the whole
       iterator-protocol round trip is skipped. */
    AObj *o = obj_of(argv[0]);
    if (o && (o->type == T_LIST || o->type == T_TUPLE || o->type == T_SET)) {
        AArr *a = (AArr *)o;
        AArr *out = (AArr *)xmalloc(sizeof(AArr));
        out->store = NULL;   /* not sharing a CoW store */
        out->stride = 1;
        out->h.type = T_LIST;
        out->h.len = a->h.len;
        out->h.cap = a->h.len;
        out->items = NULL;
        out->iitems = NULL;
        out->flags = 0;
        if (arr_packed(a)) {
            out->iitems = (int64_t *)xmalloc((size_t)(a->h.len ? a->h.len : 1) * sizeof(int64_t));
            if (a->h.len) memcpy(out->iitems, a->iitems, (size_t)a->h.len * sizeof(int64_t));
            arr_iitems_raw(out);
            out->flags = ARR_F_PACKED;
            sort_ints(out->iitems, out->h.len);
        } else if (arr_f32(a)) {
            out->iitems = (int64_t *)xmalloc(
                (size_t)(a->h.len ? a->h.len : 1) * sizeof(float));
            if (a->h.len)
                memcpy(out->iitems, a->iitems, (size_t)a->h.len * sizeof(float));
            arr_iitems_raw(out);
            out->flags = ARR_F_F32;
            arr_sort_f32(out);
        } else {
            out->items = (aval *)xmalloc((size_t)(a->h.len ? a->h.len : 1) * sizeof(aval));
            if (a->h.len) {
                if (a->items) memcpy(out->items, a->items, (size_t)a->h.len * sizeof(aval));
                else for (uint64_t i = 0; i < a->h.len; ++i) out->items[i] = arr_elem(a, i);
            }
            sort_arr(out->items, out->h.len);
        }
        return mkobj(&out->h);
    }
    aval t = collect_iterable(argv[0]);
    AArr *a = (AArr *)obj_of(t);
    if (!a) return t;
    if (arr_packed(a)) sort_ints(a->iitems, a->h.len);
    else if (arr_f32(a)) arr_sort_f32(a);
    else sort_arr(a->items, a->h.len);
    return t;
}

aval bi_reversed(uint64_t n, aval *argv) {
    want_args("reversed", n, 1, 1);
    aval tmp;
    AArr *a = iterable_arr(argv[0], &tmp);
    /* arr_elem handles packed int64 storage: ->items is NULL for packed
       lists, so indexing it directly would dereference NULL. Fill an
       exact-size buffer instead of growing an AVec. */
    uint64_t len = a->h.len;
    aval *v = (aval *)xmalloc((size_t)(len ? len : 1) * sizeof(aval));
    for (uint64_t i = 0; i < len; ++i) v[i] = arr_elem(a, len - 1 - i);
    aval r = list_from_vec(v, len, 0);
    free(v);
    return r;
}

aval bi_enumerate(uint64_t n, aval *argv) {
    want_args("enumerate", n, 1, 2);
    int64_t start = n == 2 ? expect_int64(argv[1], "enumerate() start") : 0;
    aval tmp;
    AArr *a = iterable_arr(argv[0], &tmp);
    /* Deliberately serial: each element costs two small mallocs
       (AArr + items), and spreading them over pool workers measurably
       loses to glibc arena contention (~1.5x slower at 2M elements). */
    AVec out = { NULL, 0, 0 };
    for (uint64_t i = 0; i < a->h.len; ++i) {
        aval pair[2] = { mkint_full(start + (int64_t)i), arr_elem(a, i) };
        avec_push(&out, a_tuple_new(2, pair));
    }
    aval r = list_from_vec(out.p, out.len, 0);
    free(out.p);
    return r;
}

aval bi_zip(uint64_t n, aval *argv) {
    if (n < 1) panicf("zip expected at least 1 argument, got 0");
    aval *cols = (aval *)xmalloc((size_t)n * sizeof(aval));
    AArr **carr = (AArr **)xmalloc((size_t)n * sizeof(AArr *));
    uint64_t minlen = UINT64_MAX;
    for (uint64_t j = 0; j < n; ++j) {
        /* Borrow already-materialized containers; collect the rest. The
           collected temporaries stay alive in cols[] until the rows are
           built (same retention as before). */
        AObj *co = obj_of(argv[j]);
        if (co && (co->type == T_LIST || co->type == T_TUPLE || co->type == T_SET)) {
            carr[j] = (AArr *)co;
            cols[j] = A_NONE;
        } else {
            cols[j] = collect_iterable(argv[j]);
            carr[j] = (AArr *)obj_of(cols[j]);
        }
        uint64_t l = carr[j]->h.len;
        if (l < minlen) minlen = l;
    }
    AVec out = { NULL, 0, 0 };
    aval *row = (aval *)xmalloc((size_t)n * sizeof(aval));
    for (uint64_t i = 0; i < minlen; ++i) {
        for (uint64_t j = 0; j < n; ++j)
            row[j] = arr_elem(carr[j], i);
        avec_push(&out, a_tuple_new(n, row));
    }
    free(row);
    free(carr);
    free(cols);
    aval r = list_from_vec(out.p, out.len, 0);
    free(out.p);
    return r;
}

