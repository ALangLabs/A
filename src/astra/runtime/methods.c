#include "a_runtime_internal.h"
#include "methods_internal.h"

/* ------------------------------------------------------------------ */
/* methods                                                             */
/* ------------------------------------------------------------------ */

void want_args(const char *name, uint64_t n, uint64_t min, uint64_t max) {
    if (n < min || n > max) {
        if (min == max)
            panicf("'%s' expects %llu argument(s), got %llu", name,
                   (unsigned long long)min, (unsigned long long)n);
        panicf("'%s' expects between %llu and %llu arguments, got %llu", name,
               (unsigned long long)min, (unsigned long long)max,
               (unsigned long long)n);
    }
}

/* Insertion sort: only used for tiny runs inside the merge sort below. */
static void isort_small(aval *a, uint64_t n) {
    for (uint64_t i = 1; i < n; ++i) {
        aval key = a[i];
        int64_t j = (int64_t)i - 1;
        while (j >= 0 && truthy(a_lt(key, a[j]))) {
            a[j + 1] = a[j];
            --j;
        }
        a[j + 1] = key;
    }
}

/* Stable merge sort. The previous implementation was an insertion sort, which
   is O(n^2): sorting 200k ints took 230 seconds. a_lt() is the comparison
   oracle so ints, floats, strings and tuples all keep working. */
static void msort(aval *a, aval *tmp, uint64_t n) {
    if (n <= 16) { isort_small(a, n); return; }
    uint64_t mid = n / 2;
    msort(a, tmp, mid);
    msort(a + mid, tmp, n - mid);
    uint64_t i = 0, j = mid, k = 0;
    while (i < mid && j < n) {
        /* take from the right only when strictly smaller: keeps it stable */
        if (truthy(a_lt(a[j], a[i]))) tmp[k++] = a[j++];
        else tmp[k++] = a[i++];
    }
    while (i < mid) tmp[k++] = a[i++];
    while (j < n) tmp[k++] = a[j++];
    memcpy(a, tmp, (size_t)n * sizeof(aval));
}

void sort_arr(aval *a, uint64_t n) {
    if (n < 2) return;
    aval *tmp = (aval *)xmalloc((size_t)n * sizeof(aval));
    msort(a, tmp, n);
    free(tmp);
}

/* Packed int64 arrays are the hot case (list of ints): sort them in place
   with a three-way quicksort so duplicates cost nothing. */
static void isort_int(int64_t *a, uint64_t n) {
    for (uint64_t i = 1; i < n; ++i) {
        int64_t key = a[i];
        int64_t j = (int64_t)i - 1;
        while (j >= 0 && a[j] > key) { a[j + 1] = a[j]; --j; }
        a[j + 1] = key;
    }
}

static void qsort_int(int64_t *a, uint64_t n) {
    while (n > 16) {
        int64_t lo = a[0], mid = a[n / 2], hi = a[n - 1];
        int64_t pivot = lo < mid ? (mid < hi ? mid : (lo < hi ? hi : lo))
                                 : (lo < hi ? lo : (mid < hi ? hi : mid));
        uint64_t lt = 0, i = 0, gt = n;
        while (i < gt) {
            if (a[i] < pivot) { int64_t t = a[lt]; a[lt++] = a[i]; a[i++] = t; }
            else if (a[i] > pivot) { int64_t t = a[gt - 1]; a[gt - 1] = a[i]; a[i] = t; gt--; }
            else i++;
        }
        /* recurse into the smaller side, iterate on the larger one */
        if (lt < n - gt) { qsort_int(a, lt); a += gt; n -= gt; }
        else { qsort_int(a + gt, n - gt); n = lt; }
    }
    isort_int(a, n);
}

void sort_ints(int64_t *a, uint64_t n) {
    if (n < 2) return;
    qsort_int(a, n);
}

aval collect_iterable(aval v) {
    return a_list_from_iter(v);
}

/* Defined in core_dict.c; declared here because a_runtime_internal.h is
   shared with modules owned elsewhere. */
int64_t dict_find_cstr(ADict *d, const char *s, uint64_t len);

aval a_getattr(aval obj, const char *name) {
    if (kind_of(obj) == K_DICT) {
        ADict *d = (ADict *)obj_of(obj);
        /* dict_find_cstr hashes/probes exactly like a T_STR key but skips
           the temporary AStr allocation a_str_new + dict_find needed. */
        int64_t i = dict_find_cstr(d, name, strlen(name));
        if (i >= 0) return d->pairs[i].v;
    }
    AObj *o = obj_of(obj);
    if (o && o->type == T_PYOBJ) return a_py_getattr(obj, name);
    panicf("Values of type '%s' have no field '%s'.", type_name_error_cstr(obj), name);
    return A_NONE;
}

/* Static fast path for `list.pop([i])`: the emitter proves the receiver is a
   list from Sema's type and guards the runtime kind, so this skips the
   a_method kind switch and method_seq's name dispatch. A receiver that is not
   a T_LIST at run time keeps the dynamic contract (and its error text). */
aval a_list_pop(aval list, aval idx, int64_t has_idx) {
    AObj *o = obj_of(list);
    if (o && o->type == T_LIST)
        return list_pop(list, has_idx ? expect_int64(idx, "index") : 0, has_idx != 0);
    aval args[1] = { idx };
    return a_method(list, "pop", (uint64_t)(has_idx != 0), 0, args);
}

aval a_method(aval obj, const char *name, uint64_t n, uint64_t nkw, aval *argv) {
    /* Named args only have meaning for Python-interop receivers; every
       other kind rejects them (sema already rejects them statically for
       known receiver types, so this only fires for dynamic `var` values). */
    AObj *po0 = obj_of(obj);
    if (nkw && !(po0 && po0->type == T_PYOBJ))
        panicf("'%s' object has no support for named arguments", type_name_cstr(obj));
    /* Struct receivers carry their own class method table (method name ->
       fn aval) built by the class ctor: the receiver's own class wins,
       which keeps generic/`var` dispatch correct when several classes
       declare the same method name. A miss falls through to the normal
       kind dispatch (dict builtins over the fields, then
       method_no_method). self is prepended to the call argv. */
    if (po0 && po0->type == T_STRUCT) {
        aval fns = ((AStruct *)po0)->methodFns;
        AObj *fo = obj_of(fns);
        if (fo && fo->type == T_DICT) {
            /* Same no-allocation lookup as a_getattr: method names are C
               strings, and methodFns keys are T_STR. */
            ADict *fd = (ADict *)fo;
            int64_t mi = dict_find_cstr(fd, name, strlen(name));
            if (mi >= 0) {
                aval fn = fd->pairs[mi].v;
                /* a_call copies argv into its own frame for A functions
                   and builtins consume it during the call, so a stack
                   buffer is safe for the common small-arity case. */
                aval small[24];
                aval *av2 = small;
                if (n + 1 > 24) av2 = (aval *)xmalloc((size_t)(n + 1) * sizeof(aval));
                av2[0] = obj;
                for (uint64_t i = 0; i < n; ++i) av2[i + 1] = argv[i];
                aval r = a_call(fn, n + 1, av2);
                if (av2 != small) free(av2);
                return r;
            }
        }
    }
    /* `.len()` mirrors the len() builtin for every sized value kind. Only
       the builtin container/scalar kinds are intercepted here; other
       receivers (structs reached through `var`, Python objects) keep the
       normal dispatch so user-defined `len` methods still win. */
    if (name[0] == 'l' && !strcmp(name, "len")) {
        switch (kind_of(obj)) {
        case K_STR: case K_CHAR: case K_LIST: case K_TUPLE:
        case K_SET: case K_DICT: case K_VIEW: case K_BYTES:
        case K_RANGE:
            want_args("len", n, 0, 0);
            return a_len(obj);
        default: break;
        }
    }
    switch (kind_of(obj)) {
    case K_STR: return method_str(obj, name, n, argv);
    case K_LIST:
    case K_TUPLE: return method_seq(obj, name, n, argv);
    case K_VIEW: return method_view(obj, name, n, argv);
    case K_DICT: return method_dict(obj, name, n, argv);
    case K_SET: return method_set(obj, name, n, argv);
    default: break;
    }
    AObj *po = obj_of(obj);
    if (po && po->type == T_PYOBJ)
        return a_py_call_method(obj, name, n, nkw, argv);
    return method_no_method(obj, name);
}
