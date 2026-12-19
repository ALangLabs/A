#include "a_runtime_internal.h"

/* ------------------------------------------------------------------ */
/* dict hash index                                                     */
/* ------------------------------------------------------------------ */
/* pairs[] preserves insertion order; slots[] is an open-addressed table
   (linear probing, power-of-two scap, 0 = empty, else pair index + 1)
   that maps each pair's cached hash to its index, giving O(1) lookup.

   Hash/equality consistency contract with values_equal:
   - numbers: values_equal compares int-int by int64 and int-float by
     double, so all numeric keys hash by the canonical double value
     (bits of num_to_double, -0.0 folded to +0.0). Equal keys always
     produce equal doubles, hence equal hashes; unequal keys may collide
     harmlessly (verified by values_equal).
   - str/char: hash the bytes; equal strings have equal bytes.
   - None/bool: hash the aval constant.
   - every other kind (list/tuple/dict/set/view/range/fnon/env/result/
     pyobj): a single constant hash. values_equal does deep equality and
     views compare equal across list/tuple/view kinds, so these share one
     hash domain; lookups among them probe one cluster and degrade to
     the old linear scan confined to that cluster (still verified by
     values_equal). Complex keys can never equal a simple key, so the
     domains never need to merge. */

/* a_mix64 (splitmix64 finalizer) and a_fnv1a live in
   a_runtime_internal.h. */

/* Key equality for probe steps. Every scalar that A can compare by value is
   canonical in its aval form: an inline int has one bit pattern per value,
   and A_NONE/A_TRUE/A_FALSE are constants. So a matching pair of avals is
   an answer without touching values_equal, and two distinct inline ints are
   unequal by the same argument. This removes a call per probe, which was
   most of the per-operation cost of int-keyed maps (the common case in
   counters, memo tables and histogram code). */
static inline int dict_key_eq(aval a, aval b) {
    if (a == b) return 1;
    if (a_is_int(a) && a_is_int(b)) return 0;
    /* String keys are the other hot case (churn/counter maps). Both sides
       being T_STR makes the byte compare authoritative — values_equal
       would reach the same str_eq after kind_of/is_num probing and cycle
       bookkeeping, so answer inline and skip the call entirely. T_CHAR
       and mixed kinds still fall through to values_equal, which owns the
       cross-kind rules (a char never equals a str). */
    AObj *oa = obj_of(a);
    if (oa && (oa->type == T_STR || oa->type == T_ROPE)) {
        AObj *ob = obj_of(b);
        if (ob && (ob->type == T_STR || ob->type == T_ROPE)) {
            if (oa->len != ob->len) return 0;
            if (oa->type == T_STR && ob->type == T_STR)
                return oa->len == 0 ||
                       memcmp(((AStr *)oa)->data, ((AStr *)ob)->data,
                              (size_t)oa->len) == 0;
            /* A rope involved: compare the flattened bytes (str_data
               caches the flatten, so repeat probes stay cheap). */
            uint64_t la, lb;
            const char *pa = str_data(a, &la), *pb = str_data(b, &lb);
            return la == lb &&
                   (la == 0 || memcmp(pa, pb, (size_t)la) == 0);
        }
    }
    return values_equal(a, b);
}

static uint64_t dict_key_hash(aval k) {
    /* Fast paths for the scalar keys that dominate real maps. They must
       produce exactly the hashes the generic is_num/num_to_double path
       produced: every numeric key hashes by the canonical double value
       (contract above), so inline ints and doubles — including boxed
       T_INT64 — all funnel through the same double bit pattern. */
    if (a_is_int(k)) {
        union { double d; uint64_t u; } c;
        c.d = (double)a_int_val(k);
        return a_mix64(c.u);
    }
    if (a_is_double(k)) {
        double d = a_double_val(k);
        if (d == 0.0) d = 0.0; /* -0.0 == +0.0 under values_equal */
        union { double d; uint64_t u; } c;
        c.d = d;
        return a_mix64(c.u);
    }
    if (is_int_val(k)) { /* boxed T_INT64 outside the inline range */
        union { double d; uint64_t u; } c;
        c.d = (double)int_val_full(k);
        return a_mix64(c.u);
    }
    if (a_is_none(k) || k == A_TRUE || k == A_FALSE)
        return a_mix64(k ^ UINT64_C(0x517cc1b727220a95));
    if (a_is_char(k)) {
        /* Same bytes and the same T_CHAR tag salt the boxed char produced,
           so an inline char keeps a char key's hash. */
        AStr *cs = astr_of_char(k);
        return a_mix64(a_fnv1a(cs->data, (uint64_t)cs->h.len) ^
                       ((uint64_t)T_CHAR << 56));
    }
    AObj *o = obj_of(k);
    if (o && (o->type == T_STR || o->type == T_CHAR || o->type == T_ROPE)) {
        /* FNV-1a over the bytes, then final mix. A rope hashes exactly like
           the T_STR it flattens to (same tag, same bytes). */
        uint64_t n;
        const char *p;
        if (o->type == T_ROPE) {
            AStr *f = astr_flat(k);
            p = f->data;
            n = f->h.len;
        } else {
            p = ((AStr *)o)->data;
            n = o->len;
        }
        uint64_t h = a_fnv1a(p, n);
        uint32_t tag_t = o->type == T_ROPE ? T_STR : o->type;
        return a_mix64(h ^ ((uint64_t)tag_t << 56));
    }
    /* complex/unhashable-by-value keys: one shared domain (see above) */
    return UINT64_C(0x9e3779b97f4a7c15);
}

/* `d[k]` read for codegen that already knows the receiver is a dict: the
   same panic-on-miss contract as a_getitem's T_DICT branch, without the
   kind switch and index unboxing in front of it. A receiver that is not a
   dict at run time keeps that path (the emitter guards on the object type
   and calls a_getitem in its slow block). */
/* The miss contract for every map read: one text for string keys, the
   positional one otherwise. Shared so the unboxed reads below cannot drift
   from a_dict_at. */
static void dict_panic_missing(aval k) {
    uint64_t kl = 0;
    const char *kp = kind_of(k) == K_STR ? str_data(k, &kl) : NULL;
    if (kp) {
        char buf[256];
        uint64_t n = kl < 255 ? kl : 255;
        memcpy(buf, kp, (size_t)n);
        buf[n] = '\0';
        panicf("Key %s is not in the map.", buf);
    }
    panicf("key not found");
}

/* Receiver guard and lookup for the map-read entry points, both inline so the
   hot hashed path does not pay two out-of-line calls per read (dict_of lives
   in another translation unit, and dict_find keeps the cold linear mode in the
   same frame). Both keep the exact contracts of dict_of/dict_find: a receiver
   that is not a dict still reaches dict_of's panic, and a dict below
   DICT_HASH_MIN pairs still takes dict_find's linear scan. */
static inline ADict *dict_receiver(aval v) {
    AObj *o = obj_of(v);
    if (o && is_dict_t(o->type)) return (ADict *)o;
    return dict_of(v, "dict");
}

static inline int64_t dict_lookup(ADict *d, aval k);

aval a_dict_at(aval d, aval k) {
    ADict *dp = dict_receiver(d);
    int64_t i = dict_lookup(dp, k);
    if (i < 0) dict_panic_missing(k);
    return dp->pairs[i].v;
}

/* The two halves the emitted hoisted probe calls instead of re-deriving them:
   the hash (whose numeric contract is `1 == 1.0` hashes equally) and the key
   equality (which owns the cross-kind rules). Both are the same functions the
   entry above uses, exported so a fast path cannot drift from them. */
uint64_t a_dict_hash(aval k) { return dict_key_hash(k); }
/* a_dict_at_i64's value contract for a value the emitted probe already
   loaded: a non-integral stored value panics instead of being truncated. */
int64_t a_dict_val_i64(aval v) {
    if (a_is_int(v)) return a_int_val(v);
    if (is_int_val(v)) return int_val_full(v);
    if (a_is_double(v) && a_double_val(v) == (double)(int64_t)a_double_val(v))
        return (int64_t)a_double_val(v);
    panicf("map value is not an Int");
}
int64_t a_dict_key_eq(aval a, aval b) { return dict_key_eq(a, b) ? 1 : 0; }

/* Layout the emitted hoisted probe hard-codes (mlir_emit_ad.cpp,
   emitDictHoist): ADict embeds AObj first, so the header is 16 bytes and the
   three fields the probe hoists sit at 16/24/32. APair is two avals. A change
   to any of these must change the emitter in the same commit. */
_Static_assert(sizeof(AObj) == 16, "AObj header size");
_Static_assert(offsetof(ADict, pairs) == 16, "ADict::pairs offset");
_Static_assert(offsetof(ADict, slots) == 24, "ADict::slots offset");
_Static_assert(offsetof(ADict, scap) == 32, "ADict::scap offset");
_Static_assert(offsetof(ADict, ver) == 40, "ADict::ver offset");
_Static_assert(sizeof(APair) == 16, "APair size");

/* Unboxed map reads, emitted when Sema proved the map's value type: the
   value leaves as a raw scalar so the caller's arithmetic stays unboxed
   (box -> add -> unbox per element was ~35% of a map statement). The
   receiver and key contract is a_dict_at's, including the miss panic.
   a_dict_at_f64 is total over numbers via num_to_double, so a stale claim
   can only cost a conversion, never a misread; a_dict_at_i64 refuses a
   non-integral stored value instead of truncating silently. */
double a_dict_at_f64(aval d, aval k) {
    ADict *dp = dict_receiver(d);
    int64_t i = dict_lookup(dp, k);
    if (i < 0) dict_panic_missing(k);
    return num_to_double(dp->pairs[i].v);
}

int64_t a_dict_at_i64(aval d, aval k) {
    ADict *dp = dict_receiver(d);
    int64_t i = dict_lookup(dp, k);
    if (i < 0) dict_panic_missing(k);
    aval v = dp->pairs[i].v;
    if (a_is_int(v)) return a_int_val(v);
    if (is_int_val(v)) return int_val_full(v);
    if (a_is_double(v) && a_double_val(v) == (double)(int64_t)a_double_val(v))
        return (int64_t)a_double_val(v);
    panicf("map value is not an Int");
}

/* Rebuild slots from pairs[0..len), re-deriving each key hash (the slot
   word carries the hash tag, so there is no separate hash array).
   ncap must be a power of two with load factor < 1. */
static inline uint32_t dict_tag(uint64_t h) { return (uint32_t)(h >> 32); }

/* Dicts with fewer than DICT_HASH_MIN pairs skip the slot table entirely
   and answer probes with a linear scan over pairs[]. Most dicts in real
   programs (and nearly every struct instance's field map) stay tiny, so
   this avoids a whole second allocation (slots) plus its load-factor
   slack — and a lookup on a 3-entry dict is faster without hashing the
   key at all. The table appears once the dict grows past the threshold;
   removals drop back to linear mode under the same wide hysteresis as
   the capacity shrink. */
#define DICT_HASH_MIN 8

static void dict_rehash(ADict *d, uint64_t ncap) {
    /* Grow the probe table in place when the allocator can extend it: every
       dict_put that trips the load factor otherwise pays a fresh page-table
       allocation on top of the memset, which dominates large builds. */
    d->slots = (uint64_t *)xrealloc(d->slots, (size_t)ncap * sizeof(uint64_t));
    memset(d->slots, 0, (size_t)ncap * sizeof(uint64_t));
    d->scap = ncap;
    uint64_t mask = ncap - 1;
    for (uint64_t i = 0; i < d->h.len; ++i) {
        uint64_t h = dict_key_hash(d->pairs[i].k);
        uint64_t s = h & mask;
        while (d->slots[s]) s = (s + 1) & mask;
        d->slots[s] = ((uint64_t)dict_tag(h) << 32) | (uint32_t)(i + 1);
    }
}

static void dict_reserve(ADict *d, uint64_t need) {
    /* Growth and every rehash relocate `pairs`, so a reader holding a
       hoisted pair pointer must be told even though no entry changed. */
    if (need > d->h.cap) {
        /* Doubling (pairs need no power-of-two size; see arr_next_cap for the
           1.5x array policy). A dict build allocates its pair array several
           times over, and the runtime's allocator never reuses released
           blocks, so each growth step is fresh pages: halving the number of
           steps halves that churn for a ~12% larger steady-state array. */
        uint64_t nc = d->h.cap ? d->h.cap : 4;
        while (nc < need) nc *= 2;
        d->pairs = (APair *)xrealloc(d->pairs, (size_t)nc * sizeof(APair));
        d->h.cap = nc;
        d->ver++;
    }
    if (d->scap == 0) {
        /* Stay linear below DICT_HASH_MIN; build the probe table once the
           dict is big enough for hashing to pay off. */
        if (need < DICT_HASH_MIN) return;
        uint64_t ns = 8;
        while (need * 10 > ns * 7) ns *= 2;
        dict_rehash(d, ns);
        d->ver++;
        return;
    }
    /* keep the probe table below ~70% load so lookups stay short */
    if (need * 10 > d->scap * 7) {
        uint64_t ns = d->scap;
        while (need * 10 > ns * 7) ns *= 2;
        dict_rehash(d, ns);
        d->ver++;
    }
}

static int64_t dict_find_h(ADict *d, aval k, uint64_t h) {
    if (d->scap == 0) return -1;
    uint64_t mask = d->scap - 1;
    uint64_t s = h & mask;
    const uint32_t tag = dict_tag(h);
    for (;;) {
        uint64_t w = d->slots[s];
        if (!w) return -1;
        if ((uint32_t)(w >> 32) == tag) {
            uint32_t i = (uint32_t)w - 1;
            if (dict_key_eq(d->pairs[i].k, k)) return (int64_t)i;
        }
        s = (s + 1) & mask;
    }
}

/* Probe once for `k`, returning the pair index (>= 0) or, when absent, the
   slot where it must be inserted encoded as -(slot + 1). Callers that insert
   on absence therefore never re-walk the probe chain: finding a key and
   finding its insertion point are the same scan. */
static int64_t dict_probe(ADict *d, aval k, uint64_t h) {
    uint64_t mask = d->scap ? d->scap - 1 : 0;
    uint64_t s = h & mask;
    const uint32_t tag = dict_tag(h);
    while (d->scap) {
        uint64_t w = d->slots[s];
        if (!w) break;
        if ((uint32_t)(w >> 32) == tag) {
            uint32_t i = (uint32_t)w - 1;
            if (dict_key_eq(d->pairs[i].k, k)) return (int64_t)i;
        }
        s = (s + 1) & mask;
    }
    return -(int64_t)(s + 1);
}

int64_t dict_find(ADict *d, aval k) {
    if (d->scap == 0) {
        /* Linear mode: no hash computed, just pairwise key equality. */
        for (uint64_t i = 0; i < d->h.len; ++i)
            if (dict_key_eq(d->pairs[i].k, k)) return (int64_t)i;
        return -1;
    }
    return dict_find_h(d, k, dict_key_hash(k));
}

/* Hashed lookup inlined into the map-read entry points: the probe table is the
   only mode a read loop stays in, so it gets the inline path and the linear
   mode (fewer than DICT_HASH_MIN pairs, where hashing would cost more than the
   scan) keeps the out-of-line dict_find. */
static inline int64_t dict_lookup(ADict *d, aval k) {
    if (d->scap) return dict_find_h(d, k, dict_key_hash(k));
    return dict_find(d, k);
}

/* Lookup by raw C-string bytes without materializing an AStr key.
   Produces exactly the hash dict_key_hash computes for a T_STR key
   (FNV-1a over the bytes, final mix tagged with T_STR), and accepts only
   stored T_STR pairs whose bytes match — which is precisely
   dict_key_eq's answer for a string needle: values_equal's cross-kind
   rules mean no non-str key can equal a string, and two strings compare
   by length+bytes. Used by method/attribute dispatch, where the method
   name arrives as a C string and allocating a temporary AStr per call
   was pure overhead. */
int64_t dict_find_cstr(ADict *d, const char *s, uint64_t len) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (uint64_t i = 0; i < len; ++i) {
        h ^= (unsigned char)s[i];
        h *= UINT64_C(0x100000001b3);
    }
    h = a_mix64(h ^ ((uint64_t)T_STR << 56));
    if (d->scap == 0) {
        for (uint64_t i = 0; i < d->h.len; ++i) {
            AObj *o = obj_of(d->pairs[i].k);
            if (o && (o->type == T_STR || o->type == T_ROPE) && o->len == len &&
                (len == 0 ||
                 memcmp(o->type == T_ROPE
                            ? astr_flat(d->pairs[i].k)->data
                            : ((AStr *)o)->data,
                        s, (size_t)len) == 0))
                return (int64_t)i;
        }
        return -1;
    }
    uint64_t mask = d->scap - 1;
    uint64_t sl = h & mask;
    const uint32_t tag = dict_tag(h);
    for (;;) {
        uint64_t w = d->slots[sl];
        if (!w) return -1;
        if ((uint32_t)(w >> 32) == tag) {
            uint32_t i = (uint32_t)w - 1;
            AObj *o = obj_of(d->pairs[i].k);
            if (o && (o->type == T_STR || o->type == T_ROPE) && o->len == len &&
                (len == 0 ||
                 memcmp(o->type == T_ROPE
                            ? astr_flat(d->pairs[i].k)->data
                            : ((AStr *)o)->data,
                        s, (size_t)len) == 0))
                return (int64_t)i;
        }
        sl = (sl + 1) & mask;
    }
}

/* The region barrier's own fast rejection inlined: region.c's a_region_store
   lives in another translation unit, so a scalar-keyed write paid two
   out-of-line calls per put for the two `a_is_ptr` tests that answer them
   (measured 3.4 ns per call, 6-7 ns per put of pure call overhead). An inline
   scalar never escapes a region, so nothing else can change. */
static inline void dict_barrier(ADict *d, aval v) {
    if (a_is_ptr(v)) a_region_store(d, v);
}

void dict_put(ADict *d, aval k, aval v) {
    /* Any write invalidates a live lazy iterator, including a value-only
       update (the loop may already have read that pair). */
    d->ver++;
    /* Region write barrier: keys/values escaping into a container that
       outlives their birth region must be promoted (transitively). */
    dict_barrier(d, k);
    dict_barrier(d, v);
    uint64_t h = 0;
    int have_h = 0;
    int64_t slot = -1;  /* insertion slot from this probe, -1 = unknown */
    if (d->scap) {
        h = dict_key_hash(k);
        have_h = 1;
        int64_t r = dict_probe(d, k, h);
        if (r >= 0) {
            d->pairs[r].v = v;
            return;
        }
        slot = -r - 1;
    } else {
        for (uint64_t i = 0; i < d->h.len; ++i)
            if (dict_key_eq(d->pairs[i].k, k)) {
                d->pairs[i].v = v;
                return;
            }
    }
    if (d->h.len == UINT32_MAX) panicf("dict too large");
    uint64_t scap0 = d->scap;
    dict_reserve(d, (uint64_t)d->h.len + 1);
    uint64_t idx = d->h.len;
    d->pairs[idx].k = k;
    d->pairs[idx].v = v;
    d->h.len++;
    if (!d->scap) return;  /* still in linear-scan range: no slot to fill */
    if (!have_h) h = dict_key_hash(k);
    uint64_t mask = d->scap - 1;
    uint64_t s;
    if (d->scap == scap0 && slot >= 0) {
        s = (uint64_t)slot;  /* same table: reuse the probed empty slot */
    } else {
        s = h & mask;  /* rehash moved every slot: walk the new chain */
        while (d->slots[s]) s = (s + 1) & mask;
    }
    d->slots[s] = ((uint64_t)dict_tag(h) << 32) | (uint32_t)(idx + 1);
}

/* Backward-shift re-link of the probe cluster broken by a cleared slot
   (Knuth 6.4R): walk forward from the hole; an entry at j with home h
   must move into the hole iff the hole lies on its probe path
   [h .. j], i.e. fwd(h->hole) <= fwd(h->j). Home positions are
   recomputed from keys, but only for the cluster entries actually
   visited — never the whole table. `hole` must already be cleared. */
static void dict_repair_cluster(ADict *d, uint64_t hole) {
    const uint64_t mask = d->scap - 1;
    uint64_t i = hole;   /* current hole position */
    uint64_t j = hole;
    for (;;) {
        j = (j + 1) & mask;
        uint64_t w = d->slots[j];
        if (!w) break;
        uint32_t pi = (uint32_t)w - 1;          /* pair index */
        uint64_t home = dict_key_hash(d->pairs[pi].k) & mask;
        if (((i - home) & mask) <= ((j - home) & mask)) {
            d->slots[i] = w;
            d->slots[j] = 0;
            i = j;               /* j becomes the new hole */
        }
    }
}

/* In-place slot repair after dict_remove_at's pair compaction. The probe
   table keeps its size, so every surviving pair's home slot
   (hash & mask) is unchanged — only the pair index stored in each slot
   word shifts down by one for pairs above the removed position. One pass
   over slots[] applies that shift and clears the removed entry's slot;
   dict_repair_cluster then re-links the probe cluster the cleared slot
   may have broken.

   This replaces the old dict_rehash(d, d->scap), which reallocated,
   memset and re-hashed EVERY key on every pop: O(dict size) hashing per
   removal made churn workloads (insert + periodic pop on a large map)
   quadratic. The scan here is O(scap) of plain word updates plus
   O(cluster) hashes — an order of magnitude cheaper, no allocation. */
static void dict_remove_repair(ADict *d, uint64_t removed) {
    const uint64_t mask = d->scap - 1;
    uint64_t hole = UINT64_MAX;
    for (uint64_t s = 0; s < d->scap; ++s) {
        uint64_t w = d->slots[s];
        if (!w) continue;
        uint64_t j = (uint64_t)(uint32_t)w - 1;  /* stored index was j+1 */
        if (j == removed) {
            d->slots[s] = 0;
            hole = s;
        } else if (j > removed) {
            d->slots[s] = w - 1;   /* low32 j+1 -> j: index shifted down */
        }
    }
    /* Exactly one slot referenced the removed pair; if it is somehow
       absent the table is already consistent and there is nothing to
       repair. */
    if (hole != UINT64_MAX) dict_repair_cluster(d, hole);
}

/* Remove pair i preserving insertion order of the rest; rebuilds the
   index because every pair index above i shifts down by one. */
void dict_remove_at(ADict *d, uint64_t i) {
    d->ver++;  /* removal shifts every later pair: iterators are stale */
    uint64_t tail = d->h.len - i - 1;
    memmove(d->pairs + i, d->pairs + i + 1, (size_t)tail * sizeof(APair));
    d->h.len--;
    if (d->h.len == 0) {
        dict_clear(d);
        return;
    }
    /* Wide-hysteresis shrink: only when less than 1/8 of the pair
       capacity is in use. Below DICT_HASH_MIN the probe table is dropped
       entirely (back to linear mode); otherwise slots are rebuilt at the
       smallest power-of-two that keeps load under ~70%. The rehash is
       required anyway — every pair index above i shifted down. */
    if (d->h.cap >= 16 && d->h.len * 8 < d->h.cap) {
        uint64_t nc = d->h.len + d->h.len / 2 + 4;
        d->pairs = (APair *)xrealloc(d->pairs, (size_t)nc * sizeof(APair));
        d->h.cap = nc;
        if (d->h.len < DICT_HASH_MIN) {
            free(d->slots);
            d->slots = NULL;
            d->scap = 0;
            return;
        }
        uint64_t ns = 8;
        while (d->h.len * 10 > ns * 7) ns *= 2;
        if (ns < d->scap) {
            dict_rehash(d, ns);
            return;
        }
    }
    /* Same-size table: positions are unchanged, so repair in place
       instead of rehashing every key (see dict_remove_repair). Removing
       the LAST pair shifts no indices at all — skip the table-wide scan
       and just probe for its single slot (LIFO pop pattern). */
    if (d->scap) {
        if (i == d->h.len) {
            /* pairs[i] is past h.len now but still inside the allocation
               (tail was 0, nothing overwrote it): its key/hash are intact. */
            aval k = d->pairs[i].k;
            uint64_t h = dict_key_hash(k);
            uint64_t mask = d->scap - 1;
            uint64_t s = h & mask;
            for (;;) {
                uint64_t w = d->slots[s];
                if (!w) break;                 /* cannot happen */
                if ((uint32_t)w == (uint32_t)i + 1) {
                    d->slots[s] = 0;
                    dict_repair_cluster(d, s);
                    return;
                }
                s = (s + 1) & mask;
            }
            return;
        }
        dict_remove_repair(d, i);
    }
}

/* Size both the pair array and the probe table once, for `n` entries, so a
   build that knows its final size pays no growth steps or rehashes. Advisory:
   a wrong hint only costs capacity, correctness never depends on it. */
void dict_reserve_to(ADict *d, uint64_t n) {
    if (n <= d->h.len) return;
    dict_reserve(d, n);
}

/* The emitted lazy map loop's non-dict fallback. The walk reads elements with
   a stride of 8, so the method's result must be a list; a dict receiver that
   got here anyway is answered from the same pairs the fast path would have
   read, and any other iterable is materialised. */
aval a_iter_list(aval obj, const char *method, int64_t methodLen) {
    (void)methodLen;
    aval r = a_method(obj, method, 0, 0, NULL);
    if (kind_of(r) == K_LIST || kind_of(r) == K_TUPLE) return r;
    return a_list_from_iter(r);
}

/* Concurrent-modification error for the fused `for x in m.values()` /
   `m.keys()` loop: the loop walks the dict's pairs in place, so a write that
   runs inside the body (directly, through an alias, or from a callee) has to
   stop the loop rather than let it read a relocated or re-pointed pair. */
int64_t a_dict_iter_modified(const char *name, int64_t nameLen,
                             const char *method, int64_t methodLen) {
    panicf("map '%.*s' was modified during iteration over its %.*s(): "
           "mutation during iteration (insert, update, remove, clear or "
           "reserve) invalidates the iterator",
           (int)nameLen, name, (int)methodLen, method);
    return 0;
}

void dict_clear(ADict *d) {
    d->ver++;
    /* Release both buffers: a cleared dict that stays empty (or is only
       refilled with a few entries) should not pin its peak capacity.
       dict_put/dict_find handle scap == 0 (linear mode) from scratch. */
    d->h.len = 0;
    d->h.cap = 0;
    free(d->pairs);
    d->pairs = NULL;
    free(d->slots);
    d->slots = NULL;
    d->scap = 0;
}

/* Fast `x[i]` for a receiver Sema typed NDArray (stdlib/std/math/ndarray.astra:
   class NDArray { data: [f64]; shape: [i64] }). Element access through the
   generic a_getitem -> a_method -> A-function path costs microseconds per
   element; this answers the rank-1 in-range case in C and returns the element
   as an aval. A_NONE means "not answerable here" — rank != 1, index out of
   range, a class named anything else, or a data/shape field that is not an
   array — so the emitter's slow block runs the A-level path and keeps its
   behaviour and error text. The element comes back through the same arr_elem
   accessor an A-level `x.data[i]` read uses, so the value is identical. */
aval a_nd_at(aval x, int64_t i) {
    AObj *o = obj_of(x);
    if (!o || o->type != T_STRUCT) return A_NONE;
    AStruct *st = (AStruct *)o;
    uint64_t nl = 0;
    const char *nm = kind_of(st->name) == K_STR ? str_data(st->name, &nl) : NULL;
    /* A module-qualified struct name still names the class: cut to its last
       component before the exact-name test. */
    if (nm) {
        uint64_t cut = 0;
        for (uint64_t k = 0; k < nl; k++) {
            if (nm[k] == '.') cut = k + 1;
            else if (nm[k] == ':' && k + 1 < nl && nm[k + 1] == ':') cut = k + 2;
        }
        nm += cut;
        nl -= cut;
    }
    if (!nm || nl != 7 || memcmp(nm, "NDArray", 7) != 0) return A_NONE;
    ADict *f = &st->d;
    int64_t si = dict_find_cstr(f, "shape", 5);
    int64_t di = dict_find_cstr(f, "data", 4);
    if (si < 0 || di < 0) return A_NONE;
    AObj *so = obj_of(f->pairs[si].v), *dob = obj_of(f->pairs[di].v);
    if (!so || so->type != T_LIST || !dob || dob->type != T_LIST) return A_NONE;
    AArr *shape = (AArr *)so, *data = (AArr *)dob;
    if (shape->h.len != 1) return A_NONE;
    aval sn = arr_elem(shape, 0);
    int64_t n = a_is_int(sn) ? a_int_val(sn) : int_val_full(sn);
    if (i < 0) i += n;
    if (i < 0 || i >= n || (uint64_t)i >= data->h.len) return A_NONE;
    return arr_elem(data, (uint64_t)i);
}

int set_contains(AArr *s, aval v) {
    for (uint64_t i = 0; i < s->h.len; ++i)
        if (values_equal(s->items[i], v)) return 1;
    return 0;
}

