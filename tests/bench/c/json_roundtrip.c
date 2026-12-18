#include "bench.h"

/* Minimal recursive-descent JSON parser + compact serializer, mirroring the
   work A's native json.parse / json.stringify do on the same document. */

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct JVal {
    JType t;
    int b;
    double num;
    char *str; /* J_STR, NUL-terminated */
    struct JVal **items;
    size_t n, cap;
    char **keys;
    struct JVal **vals;
    size_t ok, ocap;
} JVal;

static JVal *jnew(JType t) {
    JVal *v = (JVal *)calloc(1, sizeof(JVal));
    v->t = t;
    return v;
}

static void arr_push(JVal *a, JVal *x) {
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8;
        a->items = (JVal **)realloc(a->items, a->cap * sizeof(JVal *));
    }
    a->items[a->n++] = x;
}

static void obj_push(JVal *o, char *k, JVal *x) {
    if (o->ok == o->ocap) {
        o->ocap = o->ocap ? o->ocap * 2 : 8;
        o->keys = (char **)realloc(o->keys, o->ocap * sizeof(char *));
        o->vals = (JVal **)realloc(o->vals, o->ocap * sizeof(JVal *));
    }
    o->keys[o->ok] = k;
    o->vals[o->ok] = x;
    o->ok++;
}

static void ws(const char **p) {
    while (**p == ' ' || **p == '\n' || **p == '\t' || **p == '\r') (*p)++;
}

static JVal *parse_value(const char **p);

static char *parse_string_raw(const char **p) {
    /* *p points at the opening quote */
    (*p)++;
    size_t cap = 16, len = 0;
    char *out = (char *)malloc(cap);
    while (**p && **p != '"') {
        char c = **p;
        if (len + 8 > cap) {
            cap *= 2;
            out = (char *)realloc(out, cap);
        }
        if (c != '\\') {
            out[len++] = c;
            (*p)++;
            continue;
        }
        (*p)++;
        char e = **p;
        switch (e) {
        case 'n': out[len++] = '\n'; (*p)++; break;
        case 't': out[len++] = '\t'; (*p)++; break;
        case 'r': out[len++] = '\r'; (*p)++; break;
        case 'b': out[len++] = '\b'; (*p)++; break;
        case 'f': out[len++] = '\f'; (*p)++; break;
        case '/': out[len++] = '/'; (*p)++; break;
        case '"': out[len++] = '"'; (*p)++; break;
        case '\\': out[len++] = '\\'; (*p)++; break;
        case 'u': {
            unsigned cp = 0;
            for (int i = 1; i <= 4; i++) {
                char h = (*p)[i];
                cp <<= 4;
                if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
            }
            *p += 5;
            if (cp < 0x80) {
                out[len++] = (char)cp;
            } else if (cp < 0x800) {
                out[len++] = (char)(0xC0 | (cp >> 6));
                out[len++] = (char)(0x80 | (cp & 0x3F));
            } else {
                out[len++] = (char)(0xE0 | (cp >> 12));
                out[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[len++] = (char)(0x80 | (cp & 0x3F));
            }
            break;
        }
        default: out[len++] = e; (*p)++; break;
        }
    }
    if (**p == '"') (*p)++;
    out[len] = 0;
    return out;
}

static JVal *parse_value(const char **p) {
    ws(p);
    char c = **p;
    if (c == '{') {
        (*p)++;
        JVal *o = jnew(J_OBJ);
        ws(p);
        if (**p == '}') { (*p)++; return o; }
        for (;;) {
            ws(p);
            char *k = parse_string_raw(p);
            ws(p);
            if (**p == ':') (*p)++;
            obj_push(o, k, parse_value(p));
            ws(p);
            if (**p == ',') { (*p)++; continue; }
            if (**p == '}') (*p)++;
            return o;
        }
    }
    if (c == '[') {
        (*p)++;
        JVal *a = jnew(J_ARR);
        ws(p);
        if (**p == ']') { (*p)++; return a; }
        for (;;) {
            arr_push(a, parse_value(p));
            ws(p);
            if (**p == ',') { (*p)++; continue; }
            if (**p == ']') (*p)++;
            return a;
        }
    }
    if (c == '"') {
        JVal *s = jnew(J_STR);
        s->str = parse_string_raw(p);
        return s;
    }
    if (c == 't' && p[0] && strncmp(*p, "true", 4) == 0) {
        *p += 4;
        JVal *v = jnew(J_BOOL);
        v->b = 1;
        return v;
    }
    if (c == 'f' && strncmp(*p, "false", 5) == 0) {
        *p += 5;
        return jnew(J_BOOL);
    }
    if (c == 'n' && strncmp(*p, "null", 4) == 0) {
        *p += 4;
        return jnew(J_NULL);
    }
    {
        char *end = NULL;
        double d = strtod(*p, &end);
        *p = end;
        JVal *v = jnew(J_NUM);
        v->num = d;
        return v;
    }
}

/* ---- serializer ---- */

typedef struct {
    char *buf;
    size_t len, cap;
} Buf;

static void bput(Buf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        while (b->len + n + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 1024;
        b->buf = (char *)realloc(b->buf, b->cap);
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = 0;
}

static void bputs(Buf *b, const char *s) { bput(b, s, strlen(s)); }

static void bput_escaped(Buf *b, const char *s) {
    bput(b, "\"", 1);
    for (const char *q = s; *q; q++) {
        char c = *q;
        switch (c) {
        case '"': bput(b, "\\\"", 2); break;
        case '\\': bput(b, "\\\\", 2); break;
        case '\n': bput(b, "\\n", 2); break;
        case '\t': bput(b, "\\t", 2); break;
        case '\r': bput(b, "\\r", 2); break;
        default: bput(b, &c, 1); break;
        }
    }
    bput(b, "\"", 1);
}

static void write_value(Buf *b, const JVal *v) {
    char tmp[64];
    switch (v->t) {
    case J_NULL: bputs(b, "null"); break;
    case J_BOOL: bputs(b, v->b ? "true" : "false"); break;
    case J_NUM: {
        int n = snprintf(tmp, sizeof tmp, "%.17g", v->num);
        bput(b, tmp, (size_t)n);
        break;
    }
    case J_STR: bput_escaped(b, v->str); break;
    case J_ARR:
        bput(b, "[", 1);
        for (size_t i = 0; i < v->n; i++) {
            if (i) bput(b, ",", 1);
            write_value(b, v->items[i]);
        }
        bput(b, "]", 1);
        break;
    case J_OBJ:
        bput(b, "{", 1);
        for (size_t i = 0; i < v->ok; i++) {
            if (i) bput(b, ",", 1);
            bput_escaped(b, v->keys[i]);
            bput(b, ":", 1);
            write_value(b, v->vals[i]);
        }
        bput(b, "}", 1);
        break;
    }
}

int main(void) {
    FILE *f = fopen("tests/bench/data/doc.json", "rb");
    if (!f) {
        fprintf(stderr, "missing tests/bench/data/doc.json (run tests/bench/gen_doc.py)\\n");
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *text = (char *)malloc((size_t)sz + 1);
    if (fread(text, 1, (size_t)sz, f) != (size_t)sz) return 1;
    text[sz] = 0;
    fclose(f);

    double best_parse = BENCH_BEST_INIT;
    double best_stringify = BENCH_BEST_INIT;
    size_t count = 0;
    double acc = 0.0;
    for (int rep = 0; rep < 10; rep++) {
        double t0 = bench_now_ms();
        const char *p = text;
        JVal *doc = parse_value(&p);
        double t1 = bench_now_ms();
        Buf b = {0};
        write_value(&b, doc);
        double t2 = bench_now_ms();
        if (t1 - t0 < best_parse) best_parse = t1 - t0;
        if (t2 - t1 < best_stringify) best_stringify = t2 - t1;
        if (rep == 0) {
            /* semantic checksum: record count + sum of the score field, in
               document order, so it matches the A side exactly */
            count = doc->n;
            for (size_t i = 0; i < doc->n; i++) {
                JVal *rec = doc->items[i];
                for (size_t k = 0; k < rec->ok; k++)
                    if (strcmp(rec->keys[k], "score") == 0) acc += rec->vals[k]->num;
            }
        }
        free(b.buf);
    }
    BENCH_SINK_F(acc);
    printf("RESULT json_parse %.3f\n", best_parse);
    printf("RESULT json_stringify %.3f\n", best_stringify);
    printf("CHECK json %zu %.10f\n", count, acc);
    return 0;
}
