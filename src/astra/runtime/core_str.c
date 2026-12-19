#include "a_runtime_internal.h"

/* ------------------------------------------------------------------ */
/* strings                                                             */
/* ------------------------------------------------------------------ */

AStr *str_of(aval v, const char *what) {
    if (a_is_char(v)) return astr_of_char(v);
    AObj *o = obj_of(v);
    if (!o || (o->type != T_STR && o->type != T_CHAR && o->type != T_ROPE))
        panicf("%s must be str, not '%s'", what, type_name_cstr(v));
    return astr_flat(v);
}

/* Small immutable strings are bump-allocated from 1 MiB chunks: str(int)
   and other short conversions dominate allocation-heavy benchmarks, and
   AStr objects are never individually freed. Large strings still use
   xmalloc so a few big allocations cannot waste arena space. */
/* 128 KiB chunks: small enough that a hello-world program's RSS floor
   stays far below Python/Rust, large enough that refills stay amortized
   (each chunk is one GC registry block + arena range). */
static const size_t kSmallStrChunk = 128u << 10;
/* A_RT_TLS: the bump cursor is per-thread so parallel map/filter workers
   can allocate small strings without racing (rt_pool.c safety contract). */
static A_RT_TLS char *g_small_str = NULL;
static A_RT_TLS char *g_small_str_end = NULL;

/* Bump-allocate one AStr header+data from the small-string arena.
   Returns NULL when the object does not fit the <=256-byte arena class
   (caller falls back to xmalloc). `type` is T_STR or T_CHAR; both are
   pointer-free immutable objects, so they share the arena safely. */
static AStr *str_arena_alloc(uint64_t len, uint32_t type) {
    size_t need = sizeof(AStr) + (size_t)len + 1;
    if (need > 256) return NULL;
    need = (need + 15) & ~(size_t)15;
    if (g_small_str && a_gc_arena_stale(g_small_str)) g_small_str = NULL;
    size_t avail = g_small_str ? (size_t)(g_small_str_end - g_small_str) : 0;
    if (avail < need) {
        void *old = g_small_str;
        g_small_str = xarena(kSmallStrChunk);
        a_gc_arena_switch(old, g_small_str);
        g_small_str_end = g_small_str + kSmallStrChunk;
    }
    AStr *s = (AStr *)g_small_str;
    g_small_str += need;
    s->h.type = type;
    s->h.len = (uint32_t)len;
    s->h.cap = len + 1;
    return s;
}

aval a_str_new(const char *p, uint64_t len) {
    if (len && !p) panicf("null string data");
    AStr *s = str_arena_alloc(len, T_STR);
    if (!s) {
        s = (AStr *)xmalloc(sizeof(AStr) + (size_t)len + 1);
        s->h.type = T_STR;
        s->h.len = (uint32_t)len;
        s->h.cap = len + 1;
    }
    if (len) memcpy(s->data, p, (size_t)len);
    s->data[len] = '\0';
    return mkobj(&s->h);
}

aval a_str_new_uninit(uint64_t len) {
    AStr *s = str_arena_alloc(len, T_STR);
    if (!s) {
        s = (AStr *)xmalloc(sizeof(AStr) + (size_t)len + 1);
        s->h.type = T_STR;
        s->h.len = (uint32_t)len;
        s->h.cap = len + 1;
    }
    s->data[len] = '\0';
    return mkobj(&s->h);
}

/* Writable view of a string's storage, for native code that fills the buffer
   it just allocated (net.recv_body reads a body straight into the string). */
char *str_mut_data(aval v, uint64_t *len) {
    if (a_is_char(v)) {
        /* Immutable inline value: the caller gets a fresh buffer of the same
           bytes, so writing cannot corrupt the interned ASCII table. */
        AStr *c = astr_of_char(v);
        aval fresh = a_str_new(c->data, c->h.len);
        AStr *s = (AStr *)obj_of(fresh);
        if (len) *len = s->h.len;
        return s->data;
    }
    AObj *o = obj_of(v);
    AStr *s = str_of(v, "string");
    if (len) *len = s->h.len;
    astr_cp_uncache(s);  /* the caller is about to overwrite bytes */
    if (o->type == T_ROPE) astr_cp_uncache((AStr *)o); /* rope cp cache too */
    return s->data;
}

/* Code point of a well-formed UTF-8 sequence of `len` bytes, or UINT32_MAX
   when the bytes are not valid UTF-8 (a lone continuation byte, an
   overlong form, a truncated sequence). Invalid bytes keep a boxed char so
   indexing still round-trips the raw byte exactly as before. */
static uint32_t utf8_cp(const char *p, uint64_t len) {
    if (len == 1) {
        if ((unsigned char)p[0] < 0x80) return (uint32_t)(unsigned char)p[0];
        return UINT32_MAX;
    }
    unsigned char c = (unsigned char)p[0];
    uint32_t cp;
    if (len == 2 && (c & 0xE0) == 0xC0) cp = (uint32_t)(c & 0x1F);
    else if (len == 3 && (c & 0xF0) == 0xE0) cp = (uint32_t)(c & 0x0F);
    else if (len == 4 && (c & 0xF8) == 0xF0) cp = (uint32_t)(c & 0x07);
    else return UINT32_MAX;
    for (uint64_t i = 1; i < len; ++i) {
        unsigned char cc = (unsigned char)p[i];
        if ((cc & 0xC0) != 0x80) return UINT32_MAX;
        cp = (cp << 6) | (uint32_t)(cc & 0x3F);
    }
    /* Reject overlong encodings and surrogates: they are not code points. */
    static const uint32_t kMin[5] = { 0, 0, 0x80, 0x800, 0x10000 };
    if (cp < kMin[len] || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
        return UINT32_MAX;
    return cp;
}

aval a_char_new(const char *p, uint64_t len) {
    if (len && !p) panicf("null string data");
    /* A code point fits in the tagged payload, so the common case is a
       value: indexing a string allocates nothing at all. */
    if (len) {
        uint32_t cp = utf8_cp(p, len);
        if (cp != UINT32_MAX) return a_mkchar(cp);
    }
    /* Malformed byte: keep the boxed (T_CHAR) representation so the byte
       survives a round trip through the value. */
    AStr *s = str_arena_alloc(len, T_CHAR);
    if (!s) {
        s = (AStr *)xmalloc(sizeof(AStr) + (size_t)len + 1);
        s->h.type = T_CHAR;
        s->h.len = (uint32_t)len;
        s->h.cap = len + 1;
    }
    if (len) memcpy(s->data, p, (size_t)len);
    s->data[len] = '\0';
    return mkobj(&s->h);
}

const char *str_data(aval v, uint64_t *len) {
    AStr *s = str_of(v, "value");
    if (len) *len = s->h.len;
    return s->data;
}

/* UTF-8 helpers: strings are indexed by code point, not byte. */
int u8_len(unsigned char c) {
    if ((c & 0x80) == 0) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}
/* Word-at-a-time helper: 1 when all eight bytes are ASCII (no high bits). */
static int ascii_word(const char *p) {
    uint64_t w;
    memcpy(&w, p, sizeof w);
    return !(w & 0x8080808080808080ull);
}

uint64_t u8_count(const char *p, uint64_t n) {
    uint64_t c = 0;
    uint64_t i = 0;
    while (i < n) {
        /* ASCII fast path: text is almost always ASCII, and this loop runs for
           every find/contains/slice index conversion. */
        if (i + 8 <= n && ascii_word(p + i)) {
            i += 8;
            c += 8;
            continue;
        }
        int l = u8_len((unsigned char)p[i]);
        if (i + (uint64_t)l > n) l = 1;
        i += (uint64_t)l;
        ++c;
    }
    return c;
}
/* Map code-point index to byte offset; returns n for out-of-range (caller
   clamps the same way slice_bound does for lists). */
uint64_t cp_to_byte(const char *p, uint64_t n, int64_t cp) {
    uint64_t c = 0;
    uint64_t i = 0;
    while (i < n && c < (uint64_t)cp) {
        /* ASCII fast path: 8 code points per step. Only skip when the
           remaining count covers the whole word, so the result stays
           exact at the boundary. */
        if (i + 8 <= n && c + 8 <= (uint64_t)cp && ascii_word(p + i)) {
            i += 8;
            c += 8;
            continue;
        }
        int l = u8_len((unsigned char)p[i]);
        if (i + (uint64_t)l > n) l = 1;
        i += (uint64_t)l;
        ++c;
    }
    return i;
}

int str_eq(aval a, aval b) {
    uint64_t la, lb;
    const char *pa = str_data(a, &la), *pb = str_data(b, &lb);
    return la == lb && (la == 0 || memcmp(pa, pb, (size_t)la) == 0);
}

const char *find_bytes(const char *h, size_t hn, const char *n, size_t nn,
                              size_t from, size_t *pos) {
    if (nn == 0) {
        *pos = from <= hn ? from : hn;
        return h + *pos;
    }
    if (from > hn || nn > hn - from) return NULL;
    /* Single-byte needle (very common: count("o"), split(" "), replace):
       one memchr is the whole search — skip the memcmp-per-hit loop. */
    if (nn == 1) {
        const void *hit = memchr(h + from, n[0], hn - from);
        if (!hit) return NULL;
        *pos = (size_t)((const char *)hit - h);
        return (const char *)hit;
    }
    /* memchr for the first byte (SIMD in libc) instead of memcmp at every
       offset: a 200 KB contains() miss cost 2 ms with the naive loop. */
    size_t i = from;
    while (i + nn <= hn) {
        const void *hit = memchr(h + i, n[0], hn - nn - i + 1);
        if (!hit) return NULL;
        size_t cand = (size_t)((const char *)hit - h);
        /* Cheap last-byte check before the memcmp call: when the first
           byte is common but the tail differs (e.g. "ab" in "aaaa..."),
           most candidates die here without entering memcmp. */
        if (h[cand + nn - 1] == n[nn - 1] &&
            memcmp(h + cand, n, nn) == 0) {
            *pos = cand;
            return h + cand;
        }
        i = cand + 1;
    }
    return NULL;
}

int64_t str_find(aval hay, aval needle, int64_t start, int reverse) {
    uint64_t hn, nn;
    const char *h = str_data(hay, &hn), *n = str_data(needle, &nn);
    /* Shared code-point search core (also backs methods_str.c's bounded
       variant); see a_find_in_bytes in a_runtime_internal.h. */
    return a_find_in_bytes(h, hn, n, nn, start, reverse);
}

aval str_repeat(aval s, int64_t count) {
    uint64_t n;
    const char *p = str_data(s, &n);
    if (count <= 0 || n == 0) return a_str_new("", 0);
    if ((uint64_t)count > UINT64_MAX / n)
        panicf("repeated string is too large");
    /* Fill the result directly: routing through a Buf meant allocating the
       full output twice (Buf growth + buf_take's copy into the AStr).
       Exponential self-copy: after the first seed copy, each memcpy doubles
       the filled region, so "x"*1000 costs ~10 memcpy calls instead of
       1000 tiny ones (call overhead dominated the old loop). */
    uint64_t total = n * (uint64_t)count;
    aval outv = a_str_new_uninit(total);
    AStr *out = (AStr *)obj_of(outv);
    char *d = out->data;
    memcpy(d, p, (size_t)n);
    uint64_t filled = n;
    while (filled < total) {
        uint64_t c = filled < total - filled ? filled : total - filled;
        memcpy(d + filled, d, (size_t)c);
        filled += c;
    }
    return outv;
}

/* ------------------------------------------------------------------ */
/* ropes: O(1) string concatenation for append loops                    */
/* ------------------------------------------------------------------ */

static int astr_is_strkind(AObj *o) {
    return o && (o->type == T_STR || o->type == T_CHAR || o->type == T_ROPE);
}

aval a_str_cat(aval l, aval r) {
    AObj *lo = obj_of(l), *ro = obj_of(r);
    if (!astr_is_strkind(lo) && !a_is_char(l))
        panicf("string concat operands must be str");
    if (!astr_is_strkind(ro) && !a_is_char(r))
        panicf("string concat operands must be str");
    /* An inline char has no header: read its length and bytes through the
       materialized view instead of the object. */
    uint64_t ln = a_is_char(l) ? (uint64_t)astr_of_char(l)->h.len : lo->len;
    uint64_t rn = a_is_char(r) ? (uint64_t)astr_of_char(r)->h.len : ro->len;
    if (ln + rn > (uint64_t)UINT32_MAX) panicf("string too large");
    if ((a_is_char(l) || lo->type != T_ROPE) && (a_is_char(r) || ro->type != T_ROPE) &&
        ln + rn <= A_STR_ROPE_MIN) {
        /* Small result: same exact-size copy the old concat_str did. */
        aval outv = a_str_new_uninit(ln + rn);
        AStr *o = (AStr *)obj_of(outv);
        if (ln) memcpy(o->data, astr_flat(l)->data, (size_t)ln);
        if (rn) memcpy(o->data + ln, astr_flat(r)->data, (size_t)rn);
        return outv;
    }
    /* Rope children are objects: give an inline char its boxed string. */
    if (a_is_char(l)) l = a_str_new(astr_of_char(l)->data, ln);
    if (a_is_char(r)) r = a_str_new(astr_of_char(r)->data, rn);
    ARope *p = (ARope *)xmalloc(sizeof(ARope));
    p->h.type = T_ROPE;
    p->h.len = (uint32_t)(ln + rn);
    p->h.cap = 0;
    p->left = l;
    p->right = r;
    p->flat = A_NONE;
    return mkobj(&p->h);
}

/* Flatten a rope into its canonical flat AStr (cached in r->flat).
   Iterative in-order traversal: append loops build ropes tens of
   thousands of nodes deep, so recursion would overflow the C stack.
   A rope child that already has a flat is a leaf (one memcpy); sharing
   (DAG shapes like `s = s + s`) is handled naturally — a shared subtree
   with a cached flat is copied once per occurrence, which is exactly
   what the output requires. */
static void rope_flatten(ARope *r) {
    if (r->flat != A_NONE) return;
    aval fv = a_str_new_uninit(r->h.len);
    AStr *f = (AStr *)obj_of(fv);
    char *d = f->data;
    size_t n = 0, cap = 256;
    AObj **st = (AObj **)xmalloc(cap * sizeof(AObj *));
    st[n++] = &r->h;
    while (n) {
        AObj *o = st[--n];
        if (o->type == T_ROPE) {
            ARope *q = (ARope *)o;
            if (q->flat != A_NONE) {
                AStr *fs = (AStr *)obj_of(q->flat);
                memcpy(d, fs->data, (size_t)q->h.len);
                d += q->h.len;
                continue;
            }
            if (n + 2 > cap) {
                cap *= 2;
                st = (AObj **)xrealloc(st, cap * sizeof(AObj *));
            }
            /* Push right first so left is visited first (in-order). */
            st[n++] = obj_of(q->right);
            st[n++] = obj_of(q->left);
            continue;
        }
        AStr *s = (AStr *)o;
        if (s->h.len) memcpy(d, s->data, (size_t)s->h.len);
        d += s->h.len;
    }
    free(st);
    r->flat = fv;
}

/* String storage for an inline char. The 128 ASCII code points are interned
   once into a static table of immutable T_CHAR objects, so printing,
   comparison, hashing and concatenation never allocate for ASCII text;
   higher code points are rare per-character and materialize through the
   small-string arena (exactly what a boxed char cost before). The table is
   allocated with raw malloc, not xmalloc: it is never handed to the
   collector as a traced object (it is only ever read through pointers, and
   the aval a caller gets back is the inline value, never mkobj of a table
   entry). */
static AStr *g_char_ascii[128];

static AStr *ascii_char_str(uint32_t cp) {
    AStr *s = g_char_ascii[cp];
    if (!s) {
        s = (AStr *)malloc(sizeof(AStr) + 2);
        if (!s) panicf("out of memory");
        s->h.type = T_CHAR;
        s->h.len = 1;
        s->h.cap = 2;
        s->data[0] = (char)cp;
        s->data[1] = '\0';
        g_char_ascii[cp] = s;
    }
    return s;
}

AStr *astr_of_char(aval v) {
    uint32_t cp = a_char_cp(v);
    if (cp < 128) return ascii_char_str(cp);
    /* ENCODE: a code point -> UTF-8 bytes in a fresh arena string. */
    char buf[4];
    uint64_t n;
    if (cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    AStr *s = str_arena_alloc(n, T_CHAR);
    if (!s) {
        s = (AStr *)xmalloc(sizeof(AStr) + (size_t)n + 1);
        s->h.type = T_CHAR;
        s->h.len = (uint32_t)n;
        s->h.cap = n + 1;
    }
    memcpy(s->data, buf, (size_t)n);
    s->data[n] = '\0';
    return s;
}

AStr *astr_flat(aval v) {
    if (a_is_char(v)) return astr_of_char(v);
    AObj *o = obj_of(v);
    if (o && o->type == T_ROPE) {
        ARope *r = (ARope *)o;
        rope_flatten(r);
        return (AStr *)obj_of(r->flat);
    }
    return (AStr *)o;
}

/* Code-point count of a flat string-kind object: cache hit, else a u8_count
   scan cached in the cap word (same scheme a_len always used). Returns
   UINT32_MAX for an unflattened rope — callers that need the count go
   through a_str_cpcount/rope_cp instead. */
uint32_t astr_cp_flat(AObj *o) {
    AStr *s = (AStr *)o;
    uint32_t c = astr_cp_cached(s);
    if (c) return c - 1u;
    uint32_t cp = (uint32_t)u8_count(s->data, s->h.len);
    astr_cp_cache(s, cp);
    return cp;
}

/* cp of any string-kind object; UINT32_MAX when `o` is a rope whose count
   has not been computed yet. */
static uint32_t astr_cp_known(AObj *o) {
    if (o->type == T_ROPE) {
        uint32_t c = astr_cp_cached((AStr *)o);
        return c ? c - 1u : UINT32_MAX;
    }
    return astr_cp_flat(o);
}

/* Code-point count of a rope, cached per node in h.cap's high half
   (cp+1, 0 = unknown — same layout as AStr). Computed by an iterative
   post-order pass so deep append chains cannot overflow the C stack and
   shared subtrees (DAGs) are counted once. Amortized O(1): each rope
   node's count is computed at most once, from children's cached counts
   plus one u8_count per flat leaf. */
static uint32_t rope_cp(ARope *root) {
    uint32_t c = astr_cp_cached((AStr *)root);
    if (c) return c - 1u;
    typedef struct { AObj *o; uint32_t expanded; } CpFr;
    size_t n = 0, cap = 256;
    CpFr *st = (CpFr *)xmalloc(cap * sizeof(CpFr));
    st[n++] = (CpFr){ &root->h, 0 };
    while (n) {
        CpFr f = st[--n];
        AObj *o = f.o;
        if (o->type != T_ROPE) continue;
        ARope *q = (ARope *)o;
        uint32_t lc = astr_cp_known(obj_of(q->left));
        uint32_t rc = astr_cp_known(obj_of(q->right));
        if (lc != UINT32_MAX && rc != UINT32_MAX) {
            astr_cp_cache((AStr *)q, lc + rc);
            continue;
        }
        if (!f.expanded) {
            if (n + 1 > cap) {
                cap *= 2;
                st = (CpFr *)xrealloc(st, cap * sizeof(CpFr));
            }
            st[n++] = (CpFr){ o, 1 };
            /* Push rope children whose count is still unknown; flat
               children and already-counted ropes resolve via astr_cp_known
               when the expanded frame is revisited. */
            AObj *kids[2] = { obj_of(q->left), obj_of(q->right) };
            for (int i = 0; i < 2; ++i) {
                AObj *k = kids[i];
                if (k->type == T_ROPE && astr_cp_cached((AStr *)k) == 0) {
                    if (n + 1 > cap) {
                        cap *= 2;
                        st = (CpFr *)xrealloc(st, cap * sizeof(CpFr));
                    }
                    st[n++] = (CpFr){ k, 0 };
                }
            }
        } else {
            /* Children were processed above this frame: their counts are
               cached now, so this resolves. If a child is somehow still
               unknown (cannot happen — every unknown rope child was
               pushed), leave the node uncached rather than storing a
               wrong count. */
            lc = astr_cp_known(obj_of(q->left));
            rc = astr_cp_known(obj_of(q->right));
            if (lc != UINT32_MAX && rc != UINT32_MAX)
                astr_cp_cache((AStr *)q, lc + rc);
        }
    }
    free(st);
    c = astr_cp_cached((AStr *)root);
    return c ? c - 1u : 0;
}

uint32_t a_str_cpcount(aval v) {
    if (a_is_char(v)) return 1u;
    AObj *o = obj_of(v);
    if (o->type == T_ROPE) return rope_cp((ARope *)o);
    return astr_cp_flat(o);
}

