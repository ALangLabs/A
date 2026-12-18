#include "bench.h"

/* Build a 384 KB buffer once, then index, slice and strlen() it many times. */
int main(void) {
    const int64_t N = 12000;
    const char *chunk = "0123456789abcdef0123456789abcdef";
    double best = BENCH_BEST_INIT;
    size_t total = 0;
    for (int rep = 0; rep < BENCH_REPS; rep++) {
        char *s = (char *)malloc((size_t)N * 32 + 1);
        for (int64_t i = 0; i < N; i++) memcpy(s + i * 32, chunk, 32);
        s[N * 32] = 0;
        double t0 = bench_now_ms();
        long long hits = 0;
        for (int64_t i = 0; i < 2000; i++)
            if (s[(i * 7919) % 4096] == s[0]) hits++;
        for (int64_t i = 0; i < 20000; i++) hits += (long long)(strlen(s) % 3);
        for (int64_t i = 0; i < 500; i++) {
            size_t j = (size_t)((i * 37) % 4000);
            if (memcmp(s + j, chunk, 32) == 0) hits++;
        }
        double t1 = bench_now_ms();
        total = (size_t)hits;
        free(s);
        if (t1 - t0 < best) best = t1 - t0;
    }
    printf("RESULT rope_read %.3f\n", best);
    printf("CHECK rope_read %zu\n", total);
    return 0;
}
