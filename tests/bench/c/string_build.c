#include "bench.h"

/* Build 200k "item<i>" strings into one comma-joined buffer. */
int main(void) {
    const int64_t N = 200000;
    double best = BENCH_BEST_INIT;
    size_t total = 0;
    for (int rep = 0; rep < BENCH_REPS; rep++) {
        double t0 = bench_now_ms();
        size_t cap = 4 * 1024 * 1024;
        char *out = (char *)malloc(cap);
        size_t len = 0;
        for (int64_t i = 0; i < N; i++) {
            if (i) out[len++] = ',';
            int w = snprintf(out + len, cap - len, "item%lld", (long long)i);
            len += (size_t)w;
        }
        out[len] = 0;
        double t1 = bench_now_ms();
        total = len;
        free(out);
        if (t1 - t0 < best) best = t1 - t0;
    }
    printf("RESULT str_build %.3f\n", best);
    printf("CHECK str_build %zu\n", total);
    return 0;
}
