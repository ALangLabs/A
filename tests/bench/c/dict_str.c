#include "bench.h"

/* Open-addressing string-key hash map: 200k inserts then 200k lookups. */
#define CAP (1u << 19)
#define MASK (CAP - 1)

static char *skey[CAP];
static int64_t sval[CAP];

static inline uint64_t fnv(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h;
}

static inline void put(const char *k, int64_t v) {
    uint32_t h = (uint32_t)(fnv(k) & MASK);
    while (skey[h]) {
        if (strcmp(skey[h], k) == 0) { sval[h] = v; return; }
        h = (h + 1) & MASK;
    }
    size_t n = strlen(k) + 1;
    skey[h] = (char *)malloc(n);
    memcpy(skey[h], k, n);
    sval[h] = v;
}

static inline int get(const char *k, int64_t *out) {
    uint32_t h = (uint32_t)(fnv(k) & MASK);
    while (skey[h]) {
        if (strcmp(skey[h], k) == 0) { *out = sval[h]; return 1; }
        h = (h + 1) & MASK;
    }
    return 0;
}

int main(void) {
    const int64_t N = 200000;
    double best = BENCH_BEST_INIT;
    int64_t acc_check = 0;
    for (int rep = 0; rep < BENCH_REPS; rep++) {
        for (uint32_t i = 0; i < CAP; i++) if (skey[i]) { free(skey[i]); skey[i] = NULL; }
        double t0 = bench_now_ms();
        char buf[32];
        for (int64_t i = 0; i < N; i++) {
            snprintf(buf, sizeof buf, "key_%lld", (long long)i);
            put(buf, i);
        }
        int64_t acc = 0, v;
        for (int64_t i = 0; i < N; i++) {
            snprintf(buf, sizeof buf, "key_%lld", (long long)i);
            if (get(buf, &v)) acc++;
        }
        double t1 = bench_now_ms();
        acc_check = acc;
        if (t1 - t0 < best) best = t1 - t0;
    }
    printf("RESULT dict_str %.3f\n", best);
    printf("CHECK dict_str %lld\n", (long long)acc_check);
    return 0;
}
