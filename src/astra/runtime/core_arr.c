#include "a_runtime_internal.h"

/* ------------------------------------------------------------------ */
/* arrays / dicts / sets                                               */
/* ------------------------------------------------------------------ */

AArr *arr_of(aval v, const char *what) {
    AObj *o = obj_of(v);
    if (!o || (o->type != T_LIST && o->type != T_TUPLE && o->type != T_SET))
        panicf("%s must be a list, tuple, or set", what);
    return (AArr *)o;
}

/* Geometric growth at ~1.5x instead of doubling: still amortized O(1)
   appends, but the worst-case slack after a growth step drops from 50%
   to 33% of capacity — meaningful for the large retained lists that
   dominate RSS. */
static uint64_t arr_next_cap(uint64_t cap, uint64_t need) {
    uint64_t nc = cap ? cap : 4;
    while (nc < need) {
        uint64_t step = nc / 2;
        nc += step ? step : 1; /* cap can be as small as 1 (exact-fit lists) */
    }
    return nc;
}

/* ------------------------------------------------------------------ */
/* shared element storage (copy-on-write NDArray views)                */
/* ------------------------------------------------------------------ */

static uint32_t store_kind_of(const AArr *a) {
    if (arr_packed(a)) return ASTORE_I64;
    if (arr_boolb(a)) return ASTORE_BOOLB;
    if (arr_f32(a)) return ASTORE_F32;
    if (arr_f16(a)) return ASTORE_F16;
    if (arr_bf16(a)) return ASTORE_BF16;
    if (a->flags & ARR_F_F64) return ASTORE_F64;
    return ASTORE_AVAL;
}

/* F64 storage is aval words holding raw double bits, i.e. `items`, not
   `iitems` - only the int/byte/float kinds live in iitems. */
static int store_uses_items(uint32_t kind) {
    return kind == ASTORE_AVAL || kind == ASTORE_F64;
}

static size_t store_elem_size(uint32_t kind) {
    switch (kind) {
        case ASTORE_I64: case ASTORE_F64: return sizeof(int64_t);
        case ASTORE_BOOLB: return 1;
        case ASTORE_F32: return sizeof(float);
        case ASTORE_F16: case ASTORE_BF16: return sizeof(uint16_t);
        default: return sizeof(aval);
    }
}

/* First element of `a` inside its buffer, whatever the storage kind. */
static void *arr_elem_base(const AArr *a) {
    if (a->items) return (void *)a->items;
    return (void *)a->iitems;
}

/* Hand `a`'s current buffer to a fresh store with rc 1 and take a reference
   from `a` itself. Idempotent: an array already backed by a store keeps it. */
static AStore *arr_store_own(AArr *a) {
    if (a->store) return a->store;
    AStore *st = (AStore *)xmalloc(sizeof(AStore));
    st->rc = 1;
    st->kind = store_kind_of(a);
    st->len = a->h.cap;            /* buffer extent, in elements */
    st->data = arr_elem_base(a);
    a->store = st;
    a->flags |= ARR_F_STORE;
    return st;
}

aval a_arr_view_of(aval parent, uint64_t off, uint64_t len) {
    return a_arr_view_strided(parent, off, len, 1);
}

aval a_arr_view_strided(aval parent, uint64_t off, uint64_t len,
                        int64_t stride) {
    AArr *p = (AArr *)obj_of(parent);
    if (!p) panicf("internal: view of a non-array");
    if (stride < 1) panicf("internal: bad view stride");
    AStore *st = arr_store_own(p);
    st->rc++;
    AArr *v = (AArr *)xmalloc(sizeof(AArr));
    v->store = NULL;   /* not sharing a CoW store */
    v->stride = 1;
    v->h.type = p->h.type == T_TUPLE ? T_TUPLE : T_LIST;
    v->h.len = (uint32_t)len;
    v->h.cap = (uint32_t)len;      /* exact: never grows in place */
    v->store = st;
    /* A view of a view composes strides: p's own stride multiplies. */
    v->stride = (p->stride == 1) ? stride : p->stride * stride;
    v->flags = p->flags & (ARR_F_PACKED | ARR_F_BOOLB | ARR_F_F64 | ARR_F_F32 |
                           ARR_F_NOMIX | ARR_F_STORE);
    if (v->stride != 1) v->flags |= ARR_F_STRIDED;
    size_t esz = store_elem_size(st->kind);
    char *base = (char *)arr_elem_base(p) + (size_t)off * esz;
    if (store_uses_items(st->kind)) {
        v->items = (aval *)base;
        v->iitems = NULL;
    } else {
        v->items = NULL;
        v->iitems = (int64_t *)base;
    }
    return mkobj(&v->h);
}

int arr_cow(AArr *a) {
    if (!a->store) return 0;
    if (a->store->rc < 2) {
        /* Sole holder: take the buffer back so this header owns it again and
           may reallocate or free it. Leaving the store attached would let a
           later reserve/convert free a buffer the store still names. */
        AStore *st = a->store;
        a->store = NULL;
        a->flags &= ~ARR_F_STORE;
        a->h.cap = st->len;
        st->rc = 0;
        a_gc_free(st);
        return 1;
    }
    uint32_t kind = a->store->kind;
    size_t esz = store_elem_size(kind);
    uint64_t n = a->h.len;
    void *nb = xmalloc((size_t)(n ? n : 1) * esz);
    if (a->stride == 1) {
        memcpy(nb, arr_elem_base(a), (size_t)n * esz);
    } else {
        /* Strided view: the private copy is contiguous, element by element. */
        const char *src = (const char *)arr_elem_base(a);
        char *dst = (char *)nb;
        for (uint64_t i = 0; i < n; i++)
            memcpy(dst + (size_t)i * esz, src + (size_t)i * (size_t)a->stride * esz, esz);
    }
    a->stride = 1;
    a->flags &= ~ARR_F_STRIDED;
    a->store->rc--;
    a->store = NULL;
    a->flags &= ~ARR_F_STORE;
    a->h.cap = n;
    if (store_uses_items(kind)) {
        a->items = (aval *)nb;
        a->iitems = NULL;
        /* F64 buffers are all-double words: no pointers to scan. */
        if (kind == ASTORE_F64) a_gc_set_noscan(nb, 1);
    } else {
        a->items = NULL;
        a->iitems = (int64_t *)nb;
        arr_iitems_raw(a);          /* int64/float/byte buffers hold no avals */
    }
    return 1;
}

void arr_reserve(AArr *a, uint64_t need) {
    arr_cow(a);            /* shared buffer: take a private copy */
    /* Safety net: any caller that reserved aval capacity on a packed
       or byte-packed array first converts it back to aval storage. */
    if (arr_packed(a) || arr_boolb(a) || arr_f32(a) || arr_half(a))
        arr_ensure_aval(a);
    if (need <= a->h.cap) return;
    uint64_t nc = arr_next_cap(a->h.cap, need);
    a->items = (aval *)xrealloc(a->items, (size_t)nc * sizeof(aval));
    /* items was NULL (fresh buffer) or a realloc that kept the flag —
       re-assert NOSCAN for F64 lists whose old block did not carry it. */
    if (a->flags & ARR_F_F64) a_gc_set_noscan(a->items, 1);
    a->h.cap = nc;
}

void arr_reserve_i64(AArr *a, uint64_t need) {
    arr_cow(a);
    if (need <= a->h.cap) return;
    uint64_t nc = arr_next_cap(a->h.cap, need);
    a->iitems = (int64_t *)xrealloc(a->iitems, (size_t)nc * sizeof(int64_t));
    arr_iitems_raw(a);   /* packed int64 storage never holds pointers */
    a->h.cap = nc;
}

int arr_packed(const AArr *a) { return (a->flags & ARR_F_PACKED) != 0; }
int arr_boolb(const AArr *a) { return (a->flags & ARR_F_BOOLB) != 0; }
int arr_f32(const AArr *a) { return (a->flags & ARR_F_F32) != 0; }
int arr_f16(const AArr *a) { return (a->flags & ARR_F_F16) != 0; }
int arr_bf16(const AArr *a) { return (a->flags & ARR_F_BF16) != 0; }
int arr_half(const AArr *a) { return (a->flags & (ARR_F_F16 | ARR_F_BF16)) != 0; }

void arr_reserve_f32(AArr *a, uint64_t need) {
    arr_cow(a);
    if (need <= a->h.cap) return;
    uint64_t nc = arr_next_cap(a->h.cap, need);
    a->iitems = (int64_t *)xrealloc(a->iitems, (size_t)nc * sizeof(float));
    arr_iitems_raw(a);   /* raw float bits never hold pointers */
    a->h.cap = nc;
}

/* Convert packed int64 storage back to aval elements in place. Lazy and
   reversible: nothing here sets ARR_F_NOMIX, so a later arr_push_int /
   arr_try_pack may pack the array again if it is still all-integer. */
void arr_ensure_aval(AArr *a) {
    arr_cow(a);            /* converts this header, never a shared buffer */
    if (arr_half(a)) {
        /* Every half/bfloat16 is exactly a double, so promotion keeps
           every value and only the encoding changes. */
        int bf16 = arr_bf16(a);
        uint64_t cap = a->h.cap ? a->h.cap : 1;
        aval *items = (aval *)xmalloc((size_t)cap * sizeof(aval));
        const uint16_t *hs = arr_half_items(a);
        for (uint64_t i = 0; i < a->h.len; ++i)
            items[i] = mkdouble(a_half_to_double(hs[i], bf16));
        free(a->iitems);
        a->iitems = NULL;
        a->items = items;
        a->flags &= ~(ARR_F_F16 | ARR_F_BF16);
        return;
    }
    if (arr_f32(a)) {
        /* float -> double is exact, so every element keeps its value and
           only the aval encoding changes. */
        uint64_t cap = a->h.cap ? a->h.cap : 1;
        aval *items = (aval *)xmalloc((size_t)cap * sizeof(aval));
        const float *ff = arr_f32_items(a);
        for (uint64_t i = 0; i < a->h.len; ++i)
            items[i] = mkdouble((double)ff[i]);
        free(a->iitems);
        a->iitems = NULL;
        a->items = items;
        a->flags &= ~ARR_F_F32;
        return;
    }
    if (arr_boolb(a)) {
        uint64_t cap = a->h.cap ? a->h.cap : 1;
        aval *items = (aval *)xmalloc((size_t)cap * sizeof(aval));
        const uint8_t *bb = (const uint8_t *)a->iitems;
        for (uint64_t i = 0; i < a->h.len; ++i)
            items[i] = bb[i] ? A_TRUE : A_FALSE;
        free(a->iitems);
        a->iitems = NULL;
        a->items = items;
        a->flags &= ~ARR_F_BOOLB;
        return;
    }
    if (!arr_packed(a)) return;
    uint64_t cap = a->h.cap ? a->h.cap : 1;
    aval *items = (aval *)xmalloc((size_t)cap * sizeof(aval));
    for (uint64_t i = 0; i < a->h.len; ++i)
        items[i] = mkint_full(a->iitems[i]);
    free(a->iitems);
    a->iitems = NULL;
    a->items = items;
    a->flags &= ~(ARR_F_PACKED | ARR_F_F64);
}

/* aval -> packed. Caller must have verified every element is an int
   (is_int_val); int_val_full then cannot panic. */
static void arr_to_packed(AArr *a) {
    uint64_t cap = a->h.cap ? a->h.cap : 4;
    int64_t *iitems = (int64_t *)xmalloc((size_t)cap * sizeof(int64_t));
    for (uint64_t i = 0; i < a->h.len; ++i)
        iitems[i] = int_val_full(a->items[i]);
    free(a->items);
    a->items = NULL;
    a->iitems = iitems;
    arr_iitems_raw(a);
    a->flags = (a->flags & ~ARR_F_F64) | ARR_F_PACKED;
}

/* Pack an aval T_LIST whose elements are all integers. No-op for
   tuples/sets, already-packed arrays, and arrays marked NOMIX. */
void arr_try_pack(AArr *a) {
    if (a->h.type != T_LIST || arr_packed(a) || arr_boolb(a) || arr_f32(a) ||
        (a->flags & ARR_F_NOMIX) || (a->flags & ARR_F_HAS_VIEW))
        return;
    arr_cow(a);   /* packing reinterprets the buffer in place */
    for (uint64_t i = 0; i < a->h.len; ++i)
        if (!is_int_val(a->items[i])) {
            a->flags |= ARR_F_NOMIX;
            return;
        }
    arr_to_packed(a);
}

/* One-shot scalar densification for freshly built literals whose element
   kind the emitter proved statically: all-bool -> BOOLB bytes, all-int ->
   PACKED i64, all-double -> F64 raw words. Single O(n) scan; leaves the
   array untouched when elements are mixed or non-scalar. */
aval arr_try_scalar(aval v) {
    AObj *o = obj_of(v);
    if (!o || o->type != T_LIST) return v;
    AArr *a = (AArr *)o;
    if (arr_packed(a) || arr_boolb(a) || arr_f32(a) ||
        (a->flags & ARR_F_F64) || !a->items || a->h.len == 0)
        return v;
    arr_cow(a);   /* densification reinterprets the buffer in place */
    uint64_t n = a->h.len;
    int all_bool = 1, all_int = 1, all_dbl = 1;
    for (uint64_t i = 0; i < n; ++i) {
        aval e = a->items[i];
        if (e != A_TRUE && e != A_FALSE) all_bool = 0;
        if (!is_int_val(e)) all_int = 0;
        if (!a_is_double(e)) all_dbl = 0;
        if (!all_bool && !all_int && !all_dbl) return v;
    }
    if (all_bool) {
        uint8_t *bb = (uint8_t *)xmalloc((size_t)n);
        for (uint64_t i = 0; i < n; ++i) bb[i] = (a->items[i] == A_TRUE) ? 1 : 0;
        free(a->items);
        a->items = NULL;
        a->iitems = (int64_t *)bb;
        arr_iitems_raw(a);
        a->flags |= ARR_F_BOOLB;
    } else if (all_int) {
        arr_to_packed(a);
    } else if (all_dbl) {
        arr_f64_mark(a);   /* items stays avals; flag marks raw-double bits */
    }
    return v;
}

aval arr_elem(const AArr *a, uint64_t i) {
    size_t k = (size_t)i * (size_t)a->stride;
    if (arr_boolb(a))
        return ((const uint8_t *)a->iitems)[k] ? A_TRUE : A_FALSE;
    if (arr_f32(a)) return mkdouble((double)arr_f32_items(a)[k]);  /* promote */
    if (arr_half(a))
        return mkdouble(a_half_to_double(arr_half_items(a)[k], arr_bf16(a)));
    return arr_packed(a) ? mkint_full(a->iitems[k]) : a->items[k];
}

/* Release spare element capacity after removals (pop/remove_at/remove/
   discard/clear). Wide hysteresis: only when less than 1/8 of the
   allocation is in use and the buffer is at least 32 slots, and never
   for a list a view can still alias (ARR_F_HAS_VIEW) — view offsets are
   absolute into items[], so shrinking the buffer under a live view
   would leave its accesses out of bounds. Sets are never view parents,
   tuples never shrink, so the type check is just T_LIST/T_SET. */
void arr_shrink(AArr *a) {
    arr_cow(a);
    if (a->h.type != T_LIST && a->h.type != T_SET) return;
    if (a->flags & ARR_F_HAS_VIEW) return;
    if (a->h.cap < 32 || a->h.len * 8 >= a->h.cap) return;
    if (a->h.len == 0) {
        free(a->items);
        free(a->iitems);
        a->items = NULL;
        a->iitems = NULL;
        a->h.cap = 0;
        return;
    }
    /* ~1.5x headroom over len, matching the growth policy, so a refill
       does not immediately reallocate. */
    uint64_t nc = a->h.len + a->h.len / 2 + 4;
    if (arr_boolb(a)) {
        a->iitems = (int64_t *)xrealloc(a->iitems, (size_t)nc);
        arr_iitems_raw(a);
    } else if (arr_f32(a)) {
        a->iitems = (int64_t *)xrealloc(a->iitems, (size_t)nc * sizeof(float));
        arr_iitems_raw(a);
    } else if (arr_packed(a))
        a->iitems = (int64_t *)xrealloc(a->iitems, (size_t)nc * sizeof(int64_t));
    else
        a->items = (aval *)xrealloc(a->items, (size_t)nc * sizeof(aval));
    if (arr_packed(a)) arr_iitems_raw(a);
    else if (a->flags & ARR_F_F64) a_gc_set_noscan(a->items, 1);
    a->h.cap = nc;
}

/* Mark the root list backing a new view so arr_shrink leaves its buffer
   alone. Views are one level deep (a_slice stores the root list as
   parent), but walk defensively anyway. */
void arr_note_view(aval parent) {
    for (;;) {
        AObj *o = obj_of(parent);
        if (!o) return;
        if (o->type == T_LIST) {
            ((AArr *)o)->flags |= ARR_F_HAS_VIEW;
            return;
        }
        if (o->type != T_VIEW) return;
        parent = ((AView *)o)->parent;
    }
}

static void arr_boolb_reserve(AArr *a, uint64_t need) {
    if (need <= a->h.cap) return;
    uint64_t nc = arr_next_cap(a->h.cap, need);
    a->iitems = (int64_t *)xrealloc(a->iitems, (size_t)nc);
    arr_iitems_raw(a);
    a->h.cap = nc;
}

void arr_push(AArr *a, aval v) {
    arr_cow(a);
    if (a->h.len == UINT32_MAX) panicf("array too large");
    if (arr_boolb(a)) {
        if (v == A_TRUE || v == A_FALSE) {
            arr_boolb_reserve(a, (uint64_t)a->h.len + 1);
            ((uint8_t *)a->iitems)[a->h.len++] = (v == A_TRUE) ? 1 : 0;
            return;
        }
        arr_ensure_aval(a);
    }
    if (arr_packed(a)) {
        if (is_int_val(v)) {
            arr_reserve_i64(a, (uint64_t)a->h.len + 1);
            a->iitems[a->h.len++] = int_val_full(v);
            return;
        }
        a->flags |= ARR_F_NOMIX;
        arr_ensure_aval(a);
    }
    /* f32 storage keeps every numeric element at single precision (the
       declared element type is what put the array here), so an int or a
       double pushes as one rounding cast. Anything else — a pointer, a
       string, none — is not representable and converts the array back to
       aval storage, like every other storage kind degrading. */
    if (arr_f32(a)) {
        if (is_num(v)) {
            arr_reserve_f32(a, (uint64_t)a->h.len + 1);
            arr_f32_items(a)[a->h.len++] = (float)num_to_double(v);
            return;
        }
        arr_ensure_aval(a);
    }
    arr_reserve(a, (uint64_t)a->h.len + 1);
    /* Keep ARR_F_F64 exact as elements arrive instead of only marking
       all-double literals up front: a T_LIST that has held nothing but plain
       doubles stays marked, which is what lets the emitter's raw-double fast
       paths (index read and store) fire on rows built with `.append` and on
       lists grown by non-int pushes. The flag can only ever be added when the
       list is empty, so an array that ever held a pointer keeps it clear. */
    if (a_is_double(v)) {
        if (a->h.len == 0 && a->h.type == T_LIST) a->flags |= ARR_F_F64;
    } else if (a->flags & ARR_F_F64) {
        arr_f64_unmark(a);
    }
    a_region_store(a, v);   /* region write barrier */
    a->items[a->h.len++] = v;
}

/* Append preferring packed-int storage: on a packed array int values
   stay packed (non-int converts the whole array to aval); on an aval
   T_LIST an int value triggers a one-time all-int scan that promotes
   the array to packed storage when every existing element is an int. */
void arr_push_int(AArr *a, aval v) {
    arr_cow(a);
    if (a->h.len == UINT32_MAX) panicf("array too large");
    if (arr_boolb(a) || arr_half(a)) arr_ensure_aval(a);
    /* An f32 list keeps single-precision storage for int pushes too:
       fall through to arr_push, which truncates the value to a float
       instead of packing. */
    if (arr_f32(a)) {
        arr_push(a, v);
        return;
    }
    if (!is_int_val(v)) {
        arr_push(a, v);
        return;
    }
    if (arr_packed(a)) {
        arr_reserve_i64(a, (uint64_t)a->h.len + 1);
        a->iitems[a->h.len++] = int_val_full(v);
        return;
    }
    if (a->h.type == T_LIST && !(a->flags & ARR_F_NOMIX) &&
        !(a->flags & ARR_F_HAS_VIEW)) {
        int all_int = 1;
        for (uint64_t i = 0; i < a->h.len; ++i)
            if (!is_int_val(a->items[i])) { all_int = 0; break; }
        if (all_int) {
            arr_to_packed(a);
            arr_reserve_i64(a, (uint64_t)a->h.len + 1);
            a->iitems[a->h.len++] = int_val_full(v);
            return;
        }
        a->flags |= ARR_F_NOMIX;
    }
    arr_push(a, v);
}

/* Convert a T_LIST's element storage to float32 in place. The values keep
   their promoted meaning (each stored element is the binary32 nearest the
   double it held), so this is a representation change, not a semantics
   change: reads keep returning doubles. A list that cannot take f32
   storage keeps aval elements and is returned unchanged — a non-list
   container, a list a live T_VIEW aliases (conversion frees items[]), or
   a list holding a non-numeric element (a str/none/list has no binary32
   form). */
aval a_list_to_f32(aval v) {
    AObj *o = obj_of(v);
    if (!o || o->type != T_LIST) return v;
    AArr *a = (AArr *)o;
    /* A view's buffer belongs to its store, and this conversion frees the
       old buffer: detach first, and leave an exclusive store-backed array in
       aval storage rather than reinterpret a buffer the store owns. */
    arr_cow(a);
    if (arr_f32(a) || (a->flags & ARR_F_HAS_VIEW)) return v;
    uint64_t n = a->h.len;
    for (uint64_t i = 0; i < n; ++i)
        if (!is_num(arr_elem(a, i))) return v;
    if (n == 0) {
        /* An empty list is the one case worth marking without allocating:
           `[f32] xs = []` then appends keeps storing binary32 because
           arr_push sees the flag. */
        free(a->items);
        free(a->iitems);
        a->items = NULL;
        a->iitems = NULL;
        a->h.cap = 0;
        a->flags = (a->flags & ~(ARR_F_PACKED | ARR_F_BOOLB | ARR_F_F64)) |
                   ARR_F_F32;
        return v;
    }
    float *nf = (float *)xmalloc((size_t)n * sizeof(float));
    for (uint64_t i = 0; i < n; ++i)
        nf[i] = (float)a_arr_num(a, i, "f32 list element");
    free(a->items);
    free(a->iitems);
    a->items = NULL;
    a->iitems = (int64_t *)(void *)nf;
    a->h.cap = n;
    a->flags = (a->flags & ~(ARR_F_PACKED | ARR_F_BOOLB | ARR_F_F64)) |
               ARR_F_F32;
    arr_iitems_raw(a);
    return v;
}

/* f32list(seq) -> [f32]: a fresh list holding the elements of any sequence
   at single precision. The source is never mutated (a same-typed list is
   copied), so `f32list(xs)` is a pure "narrow a copy" operation. */
aval bi_f32list(uint64_t n, aval *argv) {
    want_args("f32list", n, 1, 1);
    AObj *o = obj_of(argv[0]);
    if (!o || (o->type != T_LIST && o->type != T_TUPLE && o->type != T_SET)) {
        aval tmp = collect_iterable(argv[0]);
        return a_list_to_f32(tmp);
    }
    return a_list_copy_f32(argv[0]);
}

/* array_dtype(xs) -> "f32" | "f64" | "i64" | "bool" | "str" | "object".
   Reports the element STORAGE an array currently has, which is what decides
   whether a kernel can read it as binary32. A non-array keeps its value
   kind name so callers can report a sensible dtype for scalars. */
aval bi_array_dtype(uint64_t n, aval *argv) {
    want_args("array_dtype", n, 1, 1);
    AObj *o = obj_of(argv[0]);
    if (o && (o->type == T_LIST || o->type == T_TUPLE || o->type == T_SET)) {
        AArr *a = (AArr *)o;
        const char *k = NULL;
        if (arr_f32(a)) k = "f32";
        else if (arr_f16(a)) k = "f16";
        else if (arr_bf16(a)) k = "bf16";
        else if (arr_packed(a)) k = "i64";
        else if (arr_boolb(a)) k = "bool";
        else if (a->flags & ARR_F_F64) k = "f64";
        else {
            int all_dbl = 1, all_int = a->h.len != 0;
            for (uint64_t i = 0; i < a->h.len && (all_dbl || all_int); ++i) {
                aval e = a->items[i];
                if (!a_is_double(e)) all_dbl = 0;
                if (!is_int_val(e)) all_int = 0;
            }
            if (all_dbl) {
                arr_f64_mark(a);   /* verified all-double: record it */
                k = "f64";
            } else if (all_int) k = "i64";
            else k = "object";
        }
        return a_str_new(k, strlen(k));
    }
    if (o && (o->type == T_STR || o->type == T_CHAR || o->type == T_ROPE))
        return a_str_new("str", 3);
    if (a_is_double(argv[0])) return a_str_new("f64", 3);
    if (is_int_val(argv[0])) return a_str_new("i64", 3);
    if (argv[0] == A_TRUE || argv[0] == A_FALSE) return a_str_new("bool", 4);
    return a_str_new("object", 6);
}

/* Ascending in-place sort of ARR_F_F32 storage. Equal (and NaN) elements
   compare 0, matching the aval path's `a_lt` ordering. */
static int cmp_f32_asc(const void *pa, const void *pb) {
    float x = *(const float *)pa, y = *(const float *)pb;
    return x < y ? -1 : x > y ? 1 : 0;
}
void arr_sort_f32(AArr *a) {
    if (a->h.len > 1)
        qsort(arr_f32_items(a), (size_t)a->h.len, sizeof(float), cmp_f32_asc);
}

/* Fresh f32-storage list holding the elements of any iterable. */
aval a_list_copy_f32(aval v) {
    return a_list_to_f32(collect_iterable(v));
}

ADict *dict_of(aval v, const char *what) {
    AObj *o = obj_of(v);
    if (!o || !is_dict_t(o->type))
        panicf("%s must be dict, not '%s'", what, type_name_cstr(v));
    return (ADict *)o;
}


/* ------------------------------------------------------------------ */
/* CoW store introspection (autograd's save/backward barrier)          */
/* ------------------------------------------------------------------ */

/* arr_shares_memory(a, b) -> 1 when both arrays are backed by one CoW store,
 * else 0. Arrays without a store (never sliced, or already detached) never
 * share through this call; the T_VIEW aliasing of plain `xs[a..b]` slices is a
 * different mechanism and is reported as 0 — this answers the CoW question
 * only, which is the one a caller can act on. */
aval bi_arr_shares_memory(uint64_t n, aval *argv) {
    want_args("arr_shares_memory", n, 2, 2);
    AObj *oa = obj_of(argv[0]);
    AObj *ob = obj_of(argv[1]);
    if (!oa || !ob) return A_FALSE;
    int ia = oa->type == T_LIST || oa->type == T_TUPLE;
    int ib = ob->type == T_LIST || ob->type == T_TUPLE;
    if (!ia || !ib) return A_FALSE;
    AStore *sa = ((AArr *)oa)->store;
    AStore *sb = ((AArr *)ob)->store;
    if (!sa || !sb || sa != sb) return A_FALSE;
    return A_TRUE;
}
