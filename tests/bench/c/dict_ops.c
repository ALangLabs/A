#include "bench.h"

/* Open-addressing int64 -> int64 hash map (C's idiomatic manual dict). */
#define CAP (1u << 21)
#define MASK (CAP - 1)

static int64_t keys[CAP];
static int64_t vals[CAP];
static unsigned char used[CAP];

static inline uint64_t mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

static inline void put(int64_t k, int64_t v) {
    uint32_t h = (uint32_t)(mix((uint64_t)k) & MASK);
    while (used[h]) {
        if (keys[h] == k) { vals[h] = v; return; }
        h = (h + 1) & MASK;
    }
    used[h] = 1;
    keys[h] = k;
    vals[h] = v;
}

static inline int get(int64_t k, int64_t *out) {
    uint32_t h = (uint32_t)(mix((uint64_t)k) & MASK);
    while (used[h]) {
        if (keys[h] == k) { *out = vals[h]; return 1; }
        h = (h + 1) & MASK;
    }
    return 0;
}

int main(void) {
    const int64_t N = 500000;
    double best = BENCH_BEST_INIT;
    int64_t acc_check = 0;
    for (int rep = 0; rep < BENCH_REPS; rep++) {
        memset(used, 0, sizeof(used));
        double t0 = bench_now_ms();
        int64_t xk = 999;
        for (int64_t i = 0; i < N; i++) {
            xk = (xk * 1103515245 + 12345) % 2147483648LL;
            put(xk % 1000000, i);
        }
        int64_t acc = 0, v;
        for (int64_t i = 0; i < N; i++) {
            xk = (xk * 1103515245 + 12345) % 2147483648LL;
            if (get(xk % 1000000, &v)) acc++;
        }
        double t1 = bench_now_ms();
        acc_check = acc;
        if (t1 - t0 < best) best = t1 - t0;
    }
    printf("RESULT dict_ops %.3f\n", best);
    printf("CHECK dict_ops %lld\n", (long long)acc_check);
    return 0;
}
